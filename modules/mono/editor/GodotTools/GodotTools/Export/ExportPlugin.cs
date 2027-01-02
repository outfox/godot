using Godot;
using System;
using System.Collections.Generic;
using System.Diagnostics.CodeAnalysis;
using System.IO;
using System.Linq;
using System.Security.Cryptography;
using System.Text;
using GodotTools.Build;
using GodotTools.Internals;
using Directory = GodotTools.Utils.Directory;
using File = GodotTools.Utils.File;
using OS = GodotTools.Utils.OS;
using Path = System.IO.Path;
using System.Globalization;

namespace GodotTools.Export
{
    public partial class ExportPlugin : EditorExportPlugin
    {
        public override string _GetName() => "C#";

        private List<string> _tempFolders = new List<string>();

        private static bool ProjectContainsDotNet()
        {
            return File.Exists(GodotSharpDirs.ProjectCsProjPath) || File.Exists(GodotSharpDirs.ProjectSlnPath);
        }

        public override string[] _GetExportFeatures(EditorExportPlatform platform, bool debug)
        {
            if (!ProjectContainsDotNet())
                return Array.Empty<string>();

            return new string[] { "dotnet" };
        }

        public override Godot.Collections.Array<Godot.Collections.Dictionary> _GetExportOptions(EditorExportPlatform platform)
        {
            var exportOptionList = new Godot.Collections.Array<Godot.Collections.Dictionary>();

            if (platform.GetOsName().Equals(OS.Platforms.Android, StringComparison.OrdinalIgnoreCase))
            {
                exportOptionList.Add
                (
                    new Godot.Collections.Dictionary()
                    {
                        {
                            "option", new Godot.Collections.Dictionary()
                            {
                                { "name", "dotnet/android_use_linux_bionic" },
                                { "type", (int)Variant.Type.Bool }
                            }
                        },
                        { "default_value", false }
                    }
                );
            }

            exportOptionList.Add
            (
                new Godot.Collections.Dictionary()
                {
                    {
                        "option", new Godot.Collections.Dictionary()
                        {
                            { "name", "dotnet/include_scripts_content" },
                            { "type", (int)Variant.Type.Bool }
                        }
                    },
                    { "default_value", false }
                }
            );
            exportOptionList.Add
            (
                new Godot.Collections.Dictionary()
                {
                    {
                        "option", new Godot.Collections.Dictionary()
                        {
                            { "name", "dotnet/include_debug_symbols" },
                            { "type", (int)Variant.Type.Bool }
                        }
                    },
                    { "default_value", true }
                }
            );
            exportOptionList.Add
            (
                new Godot.Collections.Dictionary()
                {
                    {
                        "option", new Godot.Collections.Dictionary()
                        {
                            { "name", "dotnet/embed_build_outputs" },
                            { "type", (int)Variant.Type.Bool }
                        }
                    },
                    { "default_value", false }
                }
            );
            return exportOptionList;
        }

        private void AddExceptionMessage(EditorExportPlatform platform, Exception exception)
        {
            string? exceptionMessage = exception.Message;
            if (string.IsNullOrEmpty(exceptionMessage))
            {
                exceptionMessage = $"Exception thrown: {exception.GetType().Name}";
            }

            platform.AddMessage(EditorExportPlatform.ExportMessageType.Error, "Export .NET Project", exceptionMessage);

            // We also print exceptions as we receive them to stderr.
            Console.Error.WriteLine(exception);
        }

        // With this method we can override how a file is exported in the PCK
        public override void _ExportFile(string path, string type, string[] features)
        {
            base._ExportFile(path, type, features);

            if (type != Internal.CSharpLanguageType)
                return;

            if (Path.GetExtension(path) != Internal.CSharpLanguageExtension)
                throw new ArgumentException(
                    $"Resource of type {Internal.CSharpLanguageType} has an invalid file extension: {path}",
                    nameof(path));

            if (!ProjectContainsDotNet())
            {
                GetExportPlatform().AddMessage(EditorExportPlatform.ExportMessageType.Error, "Export .NET Project", $"This project contains C# files but no project file was found at the following paths: {GodotSharpDirs.ProjectCsProjPath}, {GodotSharpDirs.ProjectSlnPath}\n" +
                    "A project file (.csproj) or solution file (.sln) is required for projects with C# files. Please ensure that one exists in the specified location and try again.");
                throw new InvalidOperationException($"{path} is a C# file but no project or solution file exists.");
            }

            // TODO: What if the source file is not part of the game's C# project?

            bool includeScriptsContent = (bool)GetOption("dotnet/include_scripts_content");

            if (!includeScriptsContent)
            {
                // We don't want to include the source code on exported games.

                // Sadly, Godot prints errors when adding an empty file (nothing goes wrong, it's just noise).
                // Because of this, we add a file which contains a line break.
                AddFile(path, System.Text.Encoding.UTF8.GetBytes("\n"), remap: false);

                // Tell the Godot exporter that we already took care of the file.
                Skip();
            }
        }

        public override void _ExportBegin(string[] features, bool isDebug, string path, uint flags)
        {
            base._ExportBegin(features, isDebug, path, flags);

            try
            {
                _ExportBeginImpl(features, isDebug, path, flags);
            }
            catch (Exception e)
            {
                AddExceptionMessage(GetExportPlatform(), e);
            }
        }

        private string? _shaderBakeTarget;
        private BakeLogger? _bakeLogger;

        // The shader compiler can report errors on worker threads and still finish the ZIP.
        private sealed partial class BakeLogger : Logger
        {
            public string Archive = "";
            public string Driver = "";
            public string? Failure;

            public override void _LogError(string function, string file, int line, string code, string rationale,
                bool editorNotify, int errorType, Godot.Collections.Array<ScriptBacktrace> scriptBacktraces)
            {
                // Native bake workers and shader containers (including WGSL translation) use ordinary errors.
                // Identify those by source, since this logger also sees unrelated export plugins.
                if (errorType != (int)ErrorType.Shader)
                {
                    if (errorType != (int)ErrorType.Error)
                        return;
                    string source = Path.GetFileName(file.Replace('\\', '/'));
                    if (source is not ("shader_baker_export_plugin.cpp" or "shader_rd.cpp" or "rendering_shader_container.cpp")
                        && !source.StartsWith("rendering_shader_container_", StringComparison.Ordinal))
                        return;
                }
                System.Threading.Interlocked.CompareExchange(ref Failure,
                    string.IsNullOrEmpty(rationale) ? code : rationale, null);
            }
        }

        // Cached scene conversions skip material discovery. Each target needs its own traversal.
        public override bool _BeginCustomizeResources(EditorExportPlatform platform, string[] features) => _shaderBakeTarget != null;
        public override ulong _GetCustomizationConfigurationHash() => _shaderBakeTarget?.Hash() ?? 0;
        public override Resource _CustomizeResource(Resource resource, string path) => null!;

        private static void OverrideBakeSetting(string setting, string value)
        {
            foreach (var property in ProjectSettings.Singleton.GetPropertyList())
            {
                string key = property["name"].AsString();
                if (key == setting || key.StartsWith(setting + ".", StringComparison.Ordinal))
                    ProjectSettings.SetSetting(key, value);
            }
        }

        private void PackShaderBakes(string[] features, string path, string directory)
        {
            string? method = System.Environment.GetEnvironmentVariable("TWODOG_SHADER_BAKE_METHOD");
            if (method != null)
            {
                // A retry can reuse the archive name, including after a skipped or interrupted attempt.
                System.IO.File.Delete(path + ".baked");
                System.IO.File.Delete(path + ".failed");
                System.IO.File.Delete(path + ".skip");
                const string driverSetting = "rendering/rendering_device/driver";
                string platform = GetExportPlatform().GetOsName();
                string? requestedDriver = System.Environment.GetEnvironmentVariable("TWODOG_SHADER_BAKE_DRIVER");
                // Web has only one baking format, even if a project feature overrides the default driver.
                if (platform == "Web")
                    requestedDriver ??= "webgpu";
                var driver = requestedDriver ?? GetExportPreset().GetProjectSetting(driverSetting).AsString();
                string? reason = driver switch
                {
                    not ("vulkan" or "d3d12" or "metal" or "webgpu") => $"invalid shader bake driver '{driver}'",
                    not "webgpu" when platform == "Web" => "Web requires the webgpu shader driver",
                    _ when !features.Contains("shader_baker") => "the preset disables baking",
                    "metal" when !OperatingSystem.IsMacOS() => "this host cannot bake metal",
                    "d3d12" when !OperatingSystem.IsWindows() => "this host cannot bake d3d12",
                    _ => null
                };
                if (reason != null)
                {
                    System.IO.File.WriteAllText(path + ".skip", $"Skipping shader baking for {GetExportPreset().GetPresetName()}: {reason}.");
                    return;
                }
                _bakeLogger = new BakeLogger { Archive = path, Driver = driver };
                Godot.OS.AddLogger(_bakeLogger);
                _shaderBakeTarget = $"{platform}/{driver}/{method}/{RenderingServer.GetCurrentRenderingDriverName()}/{GetExportPreset().GetPresetName()}";
                // Only this disposable shader archive sees the override. The final pack keeps the project's defaults.
                if (requestedDriver != null)
                    OverrideBakeSetting(driverSetting, driver);
                if (driver == "webgpu")
                    OverrideBakeSetting("rendering/renderer/rendering_method", method);
                return;
            }

            var seen = new Dictionary<string, byte[]>(StringComparer.Ordinal);
            foreach (string archive in System.IO.Directory.GetFiles(directory, "*.zip").OrderBy(p => p, StringComparer.Ordinal))
            {
                long added = 0;
                using var zip = System.IO.Compression.ZipFile.OpenRead(archive);
                foreach (var entry in zip.Entries)
                {
                    if (!entry.FullName.StartsWith(".godot/shader_cache/", StringComparison.Ordinal) ||
                        !entry.FullName.EndsWith(".cache", StringComparison.Ordinal)) continue;
                    using var stream = entry.Open();
                    byte[] bytes = new byte[checked((int)entry.Length)];
                    stream.ReadExactly(bytes);
                    byte[] hash = SHA256.HashData(bytes);
                    if (seen.TryGetValue(entry.FullName, out var previous))
                    {
                        if (!previous.SequenceEqual(hash)) throw new InvalidDataException($"Conflicting shader cache: {entry.FullName}");
                        continue;
                    }
                    seen.Add(entry.FullName, hash);
                    AddFile("res://" + entry.FullName, bytes, remap: false);
                    added += bytes.Length;
                }
                GD.Print($"2dog: {System.IO.Path.GetFileNameWithoutExtension(archive)} adds {added:N0} shader bytes.");
            }
            System.IO.File.WriteAllText(System.IO.Path.Combine(directory, "packed"), seen.Count.ToString(CultureInfo.InvariantCulture));
        }

        private void _ExportBeginImpl(string[] features, bool isDebug, string path, long flags)
        {
            _ = flags; // Unused.
            if (Internal.IsHostPack() &&
                System.Environment.GetEnvironmentVariable("TWODOG_SHADER_BAKE_DIR") is string directory)
                PackShaderBakes(features, path, directory);

            if (!ProjectContainsDotNet())
                return;

            string osName = GetExportPlatform().GetOsName();

            if (!TryDeterminePlatformFromOSName(osName, out string? platform))
                throw new NotSupportedException("Target platform not supported.");

            // 2dog: libgodot hosts publish the assemblies and runtime themselves, for host pack exports
            // (libgodot_export_pack, or an editor given '++ --2dog-host-pack') and for editors inside a host alike.
            // Pack-only web exports have nothing to publish into.
            if (Internal.IsLibGodotHostInstance() || Internal.IsHostPack()
                || (platform == OS.Platforms.Web && !path.EndsWith(".html", StringComparison.OrdinalIgnoreCase)))
            {
                return;
            }

            if (platform == OS.Platforms.Web)
                throw new NotSupportedException("C# web exports from the Godot editor are not supported; publish a 2dog web host instead.");

            if (!new[] { OS.Platforms.Windows, OS.Platforms.LinuxBSD, OS.Platforms.MacOS, OS.Platforms.Android, OS.Platforms.iOS }
                    .Contains(platform))
            {
                throw new NotImplementedException("Target platform not yet implemented.");
            }

            bool useAndroidLinuxBionic = (bool)GetOption("dotnet/android_use_linux_bionic");
            PublishConfig publishConfig = new()
            {
                BuildConfig = isDebug ? "ExportDebug" : "ExportRelease",
                IncludeDebugSymbols = (bool)GetOption("dotnet/include_debug_symbols"),
                RidOS = DetermineRuntimeIdentifierOS(platform, useAndroidLinuxBionic),
                Archs = [],
                UseTempDir = platform != OS.Platforms.iOS, // xcode project links directly to files in the publish dir, so use one that sticks around.
                BundleOutputs = true,
            };

            if (features.Contains("x86_64"))
            {
                publishConfig.Archs.Add("x86_64");
            }

            if (features.Contains("x86_32"))
            {
                publishConfig.Archs.Add("x86_32");
            }

            if (features.Contains("arm64"))
            {
                publishConfig.Archs.Add("arm64");
            }

            if (features.Contains("arm32"))
            {
                publishConfig.Archs.Add("arm32");
            }

            if (features.Contains("universal"))
            {
                if (platform == OS.Platforms.MacOS)
                {
                    publishConfig.Archs.Add("x86_64");
                    publishConfig.Archs.Add("arm64");
                }
            }

            var targets = new List<PublishConfig> { publishConfig };

            if (platform == OS.Platforms.iOS)
            {
                targets.Add(new PublishConfig
                {
                    BuildConfig = publishConfig.BuildConfig,
                    Archs = ["arm64", "x86_64"],
                    BundleOutputs = false,
                    IncludeDebugSymbols = publishConfig.IncludeDebugSymbols,
                    RidOS = OS.DotNetOS.iOSSimulator,
                    UseTempDir = false,
                });
            }

            List<string> outputPaths = new();

            bool embedBuildResults = ((bool)GetOption("dotnet/embed_build_outputs") || platform == OS.Platforms.Android) && platform != OS.Platforms.MacOS;

            var exportedJars = new HashSet<string>();

            foreach (PublishConfig config in targets)
            {
                string ridOS = config.RidOS;
                string buildConfig = config.BuildConfig;
                bool includeDebugSymbols = config.IncludeDebugSymbols;

                foreach (string arch in config.Archs)
                {
                    string ridArch = DetermineRuntimeIdentifierArch(arch);
                    string runtimeIdentifier = $"{ridOS}-{ridArch}";
                    string projectDataDirName = $"data_{GodotSharpDirs.CSharpProjectName}_{platform}_{arch}";
                    if (platform == OS.Platforms.MacOS)
                    {
                        projectDataDirName = Path.Combine("Contents", "Resources", projectDataDirName);
                    }

                    // Create temporary publish output directory.
                    string publishOutputDir;

                    if (config.UseTempDir)
                    {
                        publishOutputDir = Path.Combine(Path.GetTempPath(), "godot-publish-dotnet",
                            $"{System.Environment.ProcessId}-{buildConfig}-{runtimeIdentifier}");
                        _tempFolders.Add(publishOutputDir);
                    }
                    else
                    {
                        publishOutputDir = Path.Combine(GodotSharpDirs.ProjectBaseOutputPath, "godot-publish-dotnet",
                            $"{buildConfig}-{runtimeIdentifier}");
                    }

                    outputPaths.Add(publishOutputDir);

                    if (!Directory.Exists(publishOutputDir))
                        Directory.CreateDirectory(publishOutputDir);

                    // Execute dotnet publish.
                    if (!BuildManager.PublishProjectBlocking(buildConfig, platform,
                            runtimeIdentifier, publishOutputDir, includeDebugSymbols))
                    {
                        throw new InvalidOperationException("Failed to build project. Check MSBuild panel for details.");
                    }

                    string soExt = ridOS switch
                    {
                        OS.DotNetOS.Win or OS.DotNetOS.Win10 => "dll",
                        OS.DotNetOS.OSX or OS.DotNetOS.iOS or OS.DotNetOS.iOSSimulator => "dylib",
                        _ => "so"
                    };

                    string assemblyPath = Path.Combine(publishOutputDir, $"{GodotSharpDirs.ProjectAssemblyName}.dll");
                    string nativeAotPath = Path.Combine(publishOutputDir,
                        $"{GodotSharpDirs.ProjectAssemblyName}.{soExt}");

                    if (!File.Exists(assemblyPath) && !File.Exists(nativeAotPath))
                    {
                        throw new NotSupportedException(
                            $"Publish succeeded but project assembly not found at '{assemblyPath}' or '{nativeAotPath}'.");
                    }

                    // For ios simulator builds, skip packaging the build outputs.
                    if (!config.BundleOutputs)
                        continue;

                    var manifest = new StringBuilder();

                    // Add to the exported project shared object list or packed resources.
                    RecursePublishContents(publishOutputDir,
                        filterDir: dir =>
                        {
                            if (platform == OS.Platforms.iOS)
                            {
                                // Exclude dsym folders.
                                return !dir.EndsWith(".dsym", StringComparison.OrdinalIgnoreCase);
                            }

                            return true;
                        },
                        filterFile: file =>
                        {
                            if (platform == OS.Platforms.iOS)
                            {
                                // Exclude the dylib artifact, since it's included separately as an xcframework.
                                return Path.GetFileName(file) != $"{GodotSharpDirs.ProjectAssemblyName}.dylib";
                            }

                            return true;
                        },
                        recurseDir: dir =>
                        {
                            if (platform == OS.Platforms.iOS)
                            {
                                // Don't recurse into dsym folders.
                                return !dir.EndsWith(".dsym", StringComparison.OrdinalIgnoreCase);
                            }

                            return true;
                        },
                        addEntry: (path, isFile) =>
                        {
                            // We get called back for both directories and files, but we only package files for now.
                            if (isFile)
                            {
                                if (embedBuildResults)
                                {
                                    if (platform == OS.Platforms.Android)
                                    {
                                        string fileName = Path.GetFileName(path);

                                        if (IsSharedObject(fileName))
                                        {
                                            if (fileName.EndsWith(".so") && !fileName.StartsWith("lib"))
                                            {
                                                // Add 'lib' prefix required for all native libraries in Android.
                                                string newPath = string.Concat(path.AsSpan(0, path.Length - fileName.Length), "lib", fileName);
                                                Godot.DirAccess.RenameAbsolute(path, newPath);
                                                path = newPath;
                                            }

                                            if (fileName.EndsWith(".a"))
                                            {
                                                // Don't export static libraries for Android.
                                                return;
                                            }

                                            AddSharedObject(path, tags: new string[] { arch },
                                                Path.Join(projectDataDirName,
                                                    Path.GetRelativePath(publishOutputDir,
                                                        Path.GetDirectoryName(path)!)));

                                            return;
                                        }

                                        bool IsSharedObject(string fileName)
                                        {
                                            if (fileName.EndsWith(".jar"))
                                            {
                                                // Don't export the same jar twice. Otherwise we will have conflicts.
                                                // This can happen when exporting for multiple architectures. Dotnet
                                                // stores the jars in .godot/mono/temp/bin/Export[Debug|Release] per
                                                // target architecture. Jars are cpu agnostic so only 1 is needed.
                                                var jarName = Path.GetFileName(fileName);
                                                return exportedJars.Add(jarName);
                                            }

                                            if (fileName.EndsWith(".so") || fileName.EndsWith(".a") || fileName.EndsWith(".dex"))
                                            {
                                                return true;
                                            }

                                            return false;
                                        }
                                    }

                                    string filePath = SanitizeSlashes(Path.GetRelativePath(publishOutputDir, path));
                                    byte[] fileData = File.ReadAllBytes(path);
                                    string hash = Convert.ToBase64String(SHA512.HashData(fileData));

                                    manifest.Append(CultureInfo.InvariantCulture, $"{filePath}\t{hash}\n");

                                    AddFile($"res://.godot/mono/publish/{arch}/{filePath}", fileData, false);
                                }
                                else
                                {
                                    if (platform == OS.Platforms.iOS && path.EndsWith(".dat", StringComparison.OrdinalIgnoreCase))
                                    {
                                        AddAppleEmbeddedPlatformBundleFile(path);
                                    }
                                    else
                                    {
                                        AddSharedObject(path, tags: null,
                                            Path.Join(projectDataDirName,
                                                Path.GetRelativePath(publishOutputDir,
                                                    Path.GetDirectoryName(path)!)));
                                    }
                                }
                            }
                        });

                    if (embedBuildResults)
                    {
                        byte[] fileData = Encoding.Default.GetBytes(manifest.ToString());
                        AddFile($"res://.godot/mono/publish/{arch}/.dotnet-publish-manifest", fileData, false);
                    }
                }
            }

            if (platform == OS.Platforms.iOS)
            {
                if (outputPaths.Count > 2)
                {
                    // lipo the simulator binaries together

                    string outputPath = Path.Combine(outputPaths[1], $"{GodotSharpDirs.ProjectAssemblyName}.dylib");
                    string[] files = outputPaths
                        .Skip(1)
                        .Select(path => Path.Combine(path, $"{GodotSharpDirs.ProjectAssemblyName}.dylib"))
                        .ToArray();

                    if (!Internal.LipOCreateFile(outputPath, files))
                    {
                        throw new InvalidOperationException($"Failed to 'lipo' simulator binaries.");
                    }

                    outputPaths.RemoveRange(2, outputPaths.Count - 2);
                }

                string xcFrameworkPath = Path.Combine(GodotSharpDirs.ProjectBaseOutputPath, publishConfig.BuildConfig, $"{GodotSharpDirs.ProjectAssemblyName}_aot.xcframework");
                if (!BuildManager.GenerateXCFrameworkBlocking(outputPaths, xcFrameworkPath))
                {
                    throw new InvalidOperationException("Failed to generate xcframework.");
                }

                AddAppleEmbeddedPlatformEmbeddedFramework(xcFrameworkPath);
            }
        }

        private static void RecursePublishContents(string path, Func<string, bool> filterDir,
            Func<string, bool> filterFile, Func<string, bool> recurseDir,
            Action<string, bool> addEntry)
        {
            foreach (string file in Directory.GetFiles(path, "*", SearchOption.TopDirectoryOnly))
            {
                if (filterFile(file))
                {
                    addEntry(file, true);
                }
            }

            foreach (string dir in Directory.GetDirectories(path, "*", SearchOption.TopDirectoryOnly))
            {
                if (filterDir(dir))
                {
                    addEntry(dir, false);
                    if (recurseDir(dir))
                    {
                        RecursePublishContents(dir, filterDir, filterFile, recurseDir, addEntry);
                    }
                }
            }
        }

        private string SanitizeSlashes(string path)
        {
            if (Path.DirectorySeparatorChar == '\\')
                return path.Replace('\\', '/');
            return path;
        }

        private string DetermineRuntimeIdentifierOS(string platform, bool useAndroidLinuxBionic)
        {
            if (platform == OS.Platforms.Android && useAndroidLinuxBionic)
            {
                return OS.DotNetOS.LinuxBionic;
            }
            return OS.DotNetOSPlatformMap[platform];
        }

        private string DetermineRuntimeIdentifierArch(string arch)
        {
            return arch switch
            {
                "x86" => "x86",
                "x86_32" => "x86",
                "x64" => "x64",
                "x86_64" => "x64",
                "armeabi-v7a" => "arm",
                "arm64-v8a" => "arm64",
                "arm32" => "arm",
                "arm64" => "arm64",
                _ => throw new ArgumentOutOfRangeException(nameof(arch), arch, "Unexpected architecture")
            };
        }

        public override void _ExportEnd()
        {
            _shaderBakeTarget = null;
            if (_bakeLogger is { } logger)
            {
                _bakeLogger = null;
                Godot.OS.RemoveLogger(logger);
                if (logger.Failure is { } failure)
                    System.IO.File.WriteAllText(logger.Archive + ".failed", failure);
                else
                    System.IO.File.WriteAllText(logger.Archive + ".baked", logger.Driver);
            }
            base._ExportEnd();

            string aotTempDir = Path.Combine(Path.GetTempPath(), $"godot-aot-{System.Environment.ProcessId}");

            if (Directory.Exists(aotTempDir))
                Directory.Delete(aotTempDir, recursive: true);

            foreach (string folder in _tempFolders)
            {
                Directory.Delete(folder, recursive: true);
            }
            _tempFolders.Clear();
        }

        /// <summary>
        /// Tries to determine the platform from the export preset's platform OS name.
        /// </summary>
        /// <param name="osName">Name of the export operating system.</param>
        /// <param name="platform">Platform name for the recognized supported platform.</param>
        /// <returns>
        /// <see langword="true"/> when the platform OS name is recognized as a supported platform,
        /// <see langword="false"/> otherwise.
        /// </returns>
        private static bool TryDeterminePlatformFromOSName(string osName, [NotNullWhen(true)] out string? platform)
        {
            if (OS.PlatformFeatureMap.TryGetValue(osName, out platform))
            {
                return true;
            }

            platform = null;
            return false;
        }

        private struct PublishConfig
        {
            public bool UseTempDir;
            public bool BundleOutputs;
            public string RidOS;
            public HashSet<string> Archs;
            public string BuildConfig;
            public bool IncludeDebugSymbols;
        }
    }
}
