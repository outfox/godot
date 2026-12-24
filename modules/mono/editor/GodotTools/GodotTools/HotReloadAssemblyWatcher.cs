using System;
using System.IO;
using System.Threading;
using Godot;
using GodotTools.Build;
using GodotTools.Internals;
using JetBrains.Annotations;
using Environment = System.Environment;
using Timer = Godot.Timer;

namespace GodotTools
{
    public partial class HotReloadAssemblyWatcher : Node
    {
#nullable disable
        private Timer _watchTimer;
#nullable enable
        private FileSystemWatcher? _sources;
        private CancellationTokenSource? _build;
        private long _buildAfter;
        private Exception? _watchError;
        private volatile ScriptHotReload? _hotReload;

        public override void _EnterTree()
        {
            EditorInterface.Singleton.GetEditorSettings().SettingsChanged += ConfigureWatcher;
            ConfigureWatcher();
        }

        public override void _ExitTree()
        {
            EditorInterface.Singleton.GetEditorSettings().SettingsChanged -= ConfigureWatcher;
            StopWatching();
            _build?.Cancel();
        }

        private void StopWatching()
        {
            _sources?.Dispose();
            _sources = null;
            EndHotReload();
            Interlocked.Exchange(ref _buildAfter, 0);
        }

        internal void ConfigureWatcher()
        {
            // Embedded editor hosts can override this session without changing the user's preferences.
            if (!AppContext.TryGetSwitch("Godot.Editor.BuildOnSave", out bool enabled))
                enabled = (bool)EditorInterface.Singleton.GetEditorSettings().GetSetting(GodotSharpEditor.Settings.BuildOnSave);
            if (!enabled)
            {
                StopWatching();
                return;
            }

            if (_sources != null || !File.Exists(GodotSharpDirs.ProjectCsProjPath))
                return;

            try
            {
                _sources = new FileSystemWatcher(ProjectSettings.GlobalizePath("res://"))
                {
                    IncludeSubdirectories = true,
                    NotifyFilter = NotifyFilters.FileName | NotifyFilters.LastWrite,
                    Filters = { "*.cs", "*.csproj", "*.props", "*.targets" },
                };
                _sources.Changed += SourceChanged;
                _sources.Created += SourceChanged;
                _sources.Deleted += SourceChanged;
                _sources.Renamed += (sender, args) =>
                {
                    QueueBuild(args.OldName);
                    QueueBuild(args.Name);
                };
                _sources.Error += (_, args) => Interlocked.Exchange(ref _watchError, args.GetException());
                _hotReload = ScriptHotReload.Start();
                _sources.EnableRaisingEvents = true;
            }
            catch (Exception e) when (e is IOException or UnauthorizedAccessException or PlatformNotSupportedException)
            {
                StopWatching();
                GD.PushWarning($"Cannot watch C# project files: {e.Message}");
            }
        }

        private void SourceChanged(object sender, FileSystemEventArgs args) => QueueBuild(args.Name);

        // FileSystemWatcher callbacks run on worker threads. Only the editor timer touches Godot.
        private void QueueBuild(string? name)
        {
            if (name == null)
                return;
            foreach (string part in name.Split(Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar))
            {
                if (part is ".godot" or ".git" or "obj" or "bin")
                    return;
            }
            // Give the SDK time to acknowledge a single edited script before falling back to MSBuild.
            int delay = _hotReload?.QueueDelay(name) ?? 250;
            Interlocked.Exchange(ref _buildAfter, Environment.TickCount64 + delay);
        }

        public override void _Notification(int what)
        {
            if (what == Node.NotificationWMWindowFocusIn)
                CheckForReload();
        }

        private async void TimerTimeout()
        {
            if (Interlocked.Exchange(ref _watchError, null) is Exception error)
            {
                StopWatching();
                GD.PushWarning($"C# file watcher interrupted: {error.Message}");
                ConfigureWatcher();
                if (_sources != null)
                    Interlocked.Exchange(ref _buildAfter, Environment.TickCount64);
            }
            if (!CanWatchAssemblies() || BuildManager.IsBuilding)
                return;

            ScriptHotReload.Refresh();
            long due = Interlocked.Read(ref _buildAfter);
            if (_sources != null && due != 0)
            {
                if ((Environment.TickCount64 < due && _hotReload?.Applied != true) ||
                    Interlocked.CompareExchange(ref _buildAfter, 0, due) != due)
                    return;

                if (_hotReload?.TryConsume() == true)
                    return;

                if (!File.Exists(GodotSharpDirs.ProjectCsProjPath))
                    return;

                EndHotReload();
                using var build = new CancellationTokenSource();
                _build = build;
                try
                {
                    if (!await BuildManager.BuildProjectAsync(build.Token))
                        return;
                }
                catch (Exception e)
                {
                    if (!build.IsCancellationRequested)
                        GD.PushError($"Cannot build C# project: {e}");
                    return;
                }
                finally
                {
                    _build = null;
                }
            }
            CheckForReload();
        }

        internal void CheckForReload()
        {
            if (!CanWatchAssemblies() || (_sources != null && Interlocked.Read(ref _buildAfter) != 0))
                return;
            if (!BuildManager.CanReload || !Internal.IsAssembliesReloadingNeeded())
                return;

            BuildManager.UpdateLastValidBuildDateTime();
            EndHotReload();
            Internal.ReloadAssemblies();
        }

        // After a rebuild the SDK's deltas still target the original module.
        private void EndHotReload()
        {
            ScriptHotReload.Stop();
            _hotReload = null;
        }

        [UsedImplicitly]
        public void RestartTimer()
        {
            if (!CanWatchAssemblies())
                return;

            _watchTimer.Stop();
            _watchTimer.Start();
        }

        // Children leave the tree before their parent. Focus notifications can
        // still arrive during editor teardown, after the timer has already left.
        private bool CanWatchAssemblies() =>
            IsInsideTree() && _watchTimer != null && _watchTimer.IsInsideTree();

        public override void _Ready()
        {
            base._Ready();

            _watchTimer = new Timer
            {
                OneShot = false,
                WaitTime = 0.5f
            };
            _watchTimer.Timeout += TimerTimeout;
            AddChild(_watchTimer);
            _watchTimer.Start();
        }
    }
}
