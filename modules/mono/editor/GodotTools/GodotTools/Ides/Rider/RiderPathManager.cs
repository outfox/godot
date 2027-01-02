using System;
using System.Diagnostics;
using System.IO;
using System.Linq;
using Godot;
using GodotTools.Internals;
using JetBrains.Rider.PathLocator;

namespace GodotTools.Ides.Rider
{
    public static class RiderPathManager
    {
        internal const string EditorPathSettingName = "dotnet/editor/editor_path_optional";

        private static readonly RiderPathLocator RiderPathLocator;
        private static readonly RiderFileOpener RiderFileOpener;

        static RiderPathManager()
        {
            var riderLocatorEnvironment = new RiderLocatorEnvironment();
            RiderPathLocator = new RiderPathLocator(riderLocatorEnvironment);
            RiderFileOpener = new RiderFileOpener(riderLocatorEnvironment);
        }

        private static string? GetRiderPathFromSettings()
        {
            var editorSettings = EditorInterface.Singleton.GetEditorSettings();
            if (editorSettings.HasSetting(EditorPathSettingName))
            {
                return (string)editorSettings.GetSetting(EditorPathSettingName);
            }

            return null;
        }

        public static void InitializeIfNeeded(ExternalEditorId editor)
        {
            var editorSettings = EditorInterface.Singleton.GetEditorSettings();
            if (!editorSettings.HasSetting(EditorPathSettingName))
            {
                Globals.EditorDef(EditorPathSettingName, "");
                editorSettings.AddPropertyInfo(new Godot.Collections.Dictionary
                {
                    ["type"] = (int)Variant.Type.String,
                    ["name"] = EditorPathSettingName,
                    ["hint"] = (int)PropertyHint.File,
                    ["hint_string"] = ""
                });
            }

            var editorPath = (string)editorSettings.GetSetting(EditorPathSettingName);
            if (File.Exists(editorPath) && IsMatch(editor, editorPath))
            {
                Globals.EditorDef(EditorPathSettingName, editorPath);
                return;
            }

            var paths = RiderPathLocator.GetAllRiderPaths().Where(info => IsMatch(editor, info.Path)).ToArray();
            if (paths.Length == 0)
            {
                return;
            }

            string newPath = paths.Last().Path;
            Globals.EditorDef(EditorPathSettingName, newPath);
            editorSettings.SetSetting(EditorPathSettingName, newPath);
        }

        private static bool IsMatch(ExternalEditorId editorId, string path)
        {
            if (path.IndexOfAny(Path.GetInvalidPathChars()) != -1)
            {
                return false;
            }

            var fileInfo = new FileInfo(path);
            var name = editorId == ExternalEditorId.Fleet ? "fleet" : "rider";
            return fileInfo.Name.StartsWith(name, StringComparison.OrdinalIgnoreCase);
        }

        private static string? CheckAndUpdatePath(ExternalEditorId editorId, string? idePath)
        {
            if (File.Exists(idePath))
            {
                return idePath;
            }

            var allInfos = RiderPathLocator.GetAllRiderPaths();
            if (allInfos.Length == 0)
            {
                return null;
            }

            // RiderPathLocator includes Rider and Fleet locations.
            var matchingIde = allInfos.LastOrDefault(info => IsMatch(editorId, info.Path));
            var newPath = matchingIde.Path;
            if (string.IsNullOrEmpty(newPath))
            {
                return null;
            }

            var editorSettings = EditorInterface.Singleton.GetEditorSettings();
            editorSettings.SetSetting(EditorPathSettingName, newPath);
            Globals.EditorDef(EditorPathSettingName, newPath);
            return newPath;
        }

        public static void OpenFile(ExternalEditorId editorId, string slnPath, string scriptPath, int line, int column)
        {
            var pathFromSettings = GetRiderPathFromSettings();
            var path = CheckAndUpdatePath(editorId, pathFromSettings);
            if (string.IsNullOrEmpty(path))
            {
                GD.PushError($"Error when trying to run code editor: JetBrains Rider or Fleet. Could not find path to the editor.");
                return;
            }

            if (editorId == ExternalEditorId.Rider && System.Environment.GetEnvironmentVariable("DOTNET_WATCH") == "1")
            {
                // Rider can outlive this editor and pass its environment to unrelated projects.
                using var process = Process.Start(RiderStartInfo(path, slnPath, scriptPath, line, column));
                RiderFileOpener.AllowSetForegroundWindow(process?.Id);
                return;
            }

            RiderFileOpener.OpenFile(path, slnPath, scriptPath, line, column);
        }

        internal static ProcessStartInfo RiderStartInfo(string path, string solution, string script, int line, int column)
        {
            var start = new ProcessStartInfo(path) { UseShellExecute = false };
            if (OperatingSystem.IsMacOS())
            {
                start.FileName = "open";
                foreach (string arg in new[] { "-n", "-a", path, "--args" })
                    start.ArgumentList.Add(arg);
            }
            start.ArgumentList.Add(solution);
            if (script.Length > 0)
            {
                foreach (string arg in new[] { "--line", line.ToString(), "--column", column.ToString(), script })
                    start.ArgumentList.Add(arg);
            }

            var env = start.Environment;
            foreach (string key in env.Keys.Where(k => k == "DOTNET_WATCH" || k.StartsWith("DOTNET_WATCH_", StringComparison.Ordinal)).ToArray())
                env.Remove(key);
            env.Remove("DOTNET_MODIFIABLE_ASSEMBLIES");
            env.Remove("TWODOG_WATCH_STARTUP");
            env.Remove("TWODOG_WATCH_PROJECT");
            env.Remove("TWODOG_PLAY_HOT_RELOAD");
            env.Remove("TWODOG_PLAY_SESSION");
            if (env.TryGetValue("DOTNET_STARTUP_HOOKS", out string? hooks) && hooks != null)
            {
                var keep = hooks.Split(Path.PathSeparator, StringSplitOptions.RemoveEmptyEntries)
                    .Where(h => Path.GetFileNameWithoutExtension(h) is not ("Microsoft.Extensions.DotNetDeltaApplier" or "Microsoft.AspNetCore.Watch.BrowserRefresh"));
                string remaining = string.Join(Path.PathSeparator, keep);
                if (remaining.Length == 0)
                    env.Remove("DOTNET_STARTUP_HOOKS");
                else
                    env["DOTNET_STARTUP_HOOKS"] = remaining;
            }
            return start;
        }
    }
}
