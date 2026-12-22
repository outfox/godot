using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Reflection.Metadata;
using System.Threading;
using Godot;
using GodotTools.Internals;
using Microsoft.CodeAnalysis.CSharp;
using Microsoft.CodeAnalysis.CSharp.Syntax;

[assembly: MetadataUpdateHandler(typeof(GodotTools.ScriptHotReload))]

namespace GodotTools;

internal sealed class ScriptHotReload
{
    private static int _redraw;
    private static volatile ScriptHotReload? _session;
    private readonly Dictionary<string, string> _scripts = new();
    private readonly Guid _module;
    private string? _pending;
    private volatile bool _applied;
    private volatile bool _warmedUp;
    internal bool Applied => _applied;

    // The SDK invokes this on a worker thread. Never retain collectible types or call Godot here.
    public static void UpdateApplication(Type[]? updatedTypes)
    {
        Interlocked.Exchange(ref _redraw, 1);
        var session = _session;
        if (session == null || updatedTypes == null)
            return;

        foreach (var type in updatedTypes)
        {
            if (type.Module.ModuleVersionId != session._module)
                continue;
            foreach (var script in type.GetCustomAttributes<ScriptPathAttribute>(false))
            {
                lock (session)
                {
                    if (session._pending == script.Path)
                        session._applied = true;
                }
            }
        }
    }

    internal static void Refresh()
    {
        if (Interlocked.Exchange(ref _redraw, 0) == 0)
            return;

        // CanvasItem caches _Draw commands until explicitly invalidated.
        foreach (var root in EditorInterface.Singleton.GetOpenSceneRoots())
        {
            if (root is CanvasItem canvas)
                canvas.QueueRedraw();
            foreach (var item in root.FindChildren("*", "CanvasItem", true, false).OfType<CanvasItem>())
                item.QueueRedraw();
        }
    }

    internal static ScriptHotReload? Start()
    {
        if (!MetadataUpdater.IsSupported || System.Environment.GetEnvironmentVariable("DOTNET_WATCH") != "1")
            return null;

        var project = AppDomain.CurrentDomain.GetAssemblies().FirstOrDefault(a =>
            a.IsCollectible && a.GetName().Name == GodotSharpDirs.ProjectAssemblyName);
        if (project?.GetCustomAttribute<AssemblyHasScriptsAttribute>()?.ScriptTypes is not { } types)
            return null;

        var session = new ScriptHotReload(project.ManifestModule.ModuleVersionId);
        foreach (var type in types)
        foreach (var script in type.GetCustomAttributes<ScriptPathAttribute>(false))
        {
            if (ReadScript(script.Path) is { } source)
                session._scripts[script.Path] = source;
        }
        _session = session;
        return session;
    }

    private ScriptHotReload(Guid module) => _module = module;

    internal static void Stop() => _session = null;

    private static string? ReadScript(string path)
    {
        try { return File.ReadAllText(ProjectSettings.GlobalizePath(path)); }
        catch (IOException) { return null; }
        catch (UnauthorizedAccessException) { return null; }
    }

    internal int QueueDelay(string name)
    {
        string path = "res://" + name.Replace('\\', '/');
        lock (this)
        {
            _applied = false;
            _pending = (_pending == null || _pending == path) && _scripts.ContainsKey(path) ? path : "";
            // Loading a large game's compilation on the first edit can take several seconds.
            return _pending.Length == 0 ? 250 : _warmedUp ? 3000 : 10000;
        }
    }

    internal bool TryConsume()
    {
        string? path;
        lock (this)
        {
            path = _pending;
            _pending = null;
            if (!_applied || string.IsNullOrEmpty(path))
                return false;
        }

        // A successful SDK update can still add exports. Godot needs fresh script metadata for those.
        if (ReadScript(path) is not { } current || OutsideMethods(current) is not { } shape ||
            shape != OutsideMethods(_scripts[path]))
            return false;
        _warmedUp = true;
        return true;
    }

    private static string? OutsideMethods(string source)
    {
        var root = CSharpSyntaxTree.ParseText(source).GetRoot();
        if (root.ContainsDiagnostics)
            return null;
        var text = new System.Text.StringBuilder(source);
        foreach (var method in root.DescendantNodes().OfType<MethodDeclarationSyntax>().Reverse())
        {
            var body = method.Body?.Span ?? method.ExpressionBody?.Span;
            if (body.HasValue)
                text.Remove(body.Value.Start, body.Value.Length);
        }
        return text.ToString();
    }
}
