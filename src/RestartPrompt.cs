// Part of unity-openxr-linux. Installed into the Linux editor's built-in com.unity.modules.xr
// package (never into a project), next to the libUnityOpenXR.so stub.
//
// The editor wrapper can only load the OpenXR plugin build a project needs at launch. When a
// session doesn't match what the project needs now (OpenXR added or changed version during the
// session, editor started without the wrapper, or not running on Vulkan), this prepares the
// right build in the background and offers to restart the editor.
#if UNITY_EDITOR_LINUX
using System;
using System.Collections.Concurrent;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Threading;
using UnityEditor;
using UnityEngine;
using UnityEngine.Rendering;
using Debug = UnityEngine.Debug;
using PackageInfo = UnityEditor.PackageManager.PackageInfo;

namespace UnityOpenXRLinux
{
    [InitializeOnLoad]
    static class RestartPrompt
    {
        const string k_Package = "com.unity.xr.openxr";
        const string k_CheckedKey = "UnityOpenXRLinux.CheckedPackage";
        const string k_DeclinedKey = "UnityOpenXRLinux.DeclinedLibDir";
        const int k_NoOpenXR = 3; // uox.py prepare exit code

        static readonly string s_Store = Environment.GetEnvironmentVariable("UOX_STORE") ??
            Path.Combine(Environment.GetEnvironmentVariable("HOME") ?? "~", ".local/share/unity-openxr-linux");
        static readonly ConcurrentQueue<Action> s_MainThread = new ConcurrentQueue<Action>();

        static RestartPrompt()
        {
            if (Application.isBatchMode || !string.IsNullOrEmpty(Environment.GetEnvironmentVariable("UOX_DISABLE")))
                return;

            var package = PackageInfo.GetAllRegisteredPackages().FirstOrDefault(p => p.name == k_Package);
            if (package == null)
                return;

            // Only check once per package change per session (every script reload re-runs this).
            var packageKey = package.version + "|" + package.resolvedPath;
            if (SessionState.GetString(k_CheckedKey, "") == packageKey)
                return;
            SessionState.SetString(k_CheckedKey, packageKey);

            var project = Path.GetDirectoryName(Application.dataPath);
            var onVulkan = SystemInfo.graphicsDeviceType == GraphicsDeviceType.Vulkan;
            EditorApplication.update += RunMainThreadActions;
            new Thread(() => Prepare(project, package.version, onVulkan)) { IsBackground = true }.Start();
        }

        static void RunMainThreadActions()
        {
            // Never prompt for (or perform) a restart while assets are importing or scripts are
            // compiling: quitting mid-import leaves the asset database half-written.
            if (EditorApplication.isUpdating || EditorApplication.isCompiling)
                return;
            while (s_MainThread.TryDequeue(out var action))
                action();
        }

        // Background thread: builds (or finds) the plugin for the project's current OpenXR version.
        static void Prepare(string project, string version, bool onVulkan)
        {
            string libDir = null, error = null;
            try
            {
                var start = new ProcessStartInfo("python3",
                    $"-I {Quote(Path.Combine(s_Store, "uox.py"))} prepare {Quote(project)}")
                {
                    UseShellExecute = false,
                    RedirectStandardOutput = true,
                    RedirectStandardError = true,
                    CreateNoWindow = true,
                };
                using (var process = Process.Start(start))
                {
                    var stderrTask = process.StandardError.ReadToEndAsync();
                    var stdout = process.StandardOutput.ReadToEnd();
                    process.WaitForExit();
                    if (process.ExitCode == 0)
                        libDir = stdout.Trim().Split('\n').Last().Trim();
                    else if (process.ExitCode != k_NoOpenXR)
                        error = stderrTask.Result.Trim();
                }
            }
            catch (Exception e)
            {
                error = e.Message;
            }
            s_MainThread.Enqueue(() => OnPrepared(project, version, onVulkan, libDir, error));
        }

        static void OnPrepared(string project, string version, bool onVulkan, string libDir, string error)
        {
            if (error != null)
            {
                Debug.LogWarning($"[unity-openxr-linux] Couldn't set up OpenXR {version} for Linux:\n{error}");
                return;
            }
            if (string.IsNullOrEmpty(libDir))
                return;

            var sessionLibDir = Environment.GetEnvironmentVariable("UOX_SESSION_LIBDIR");
            var forceVulkan = string.IsNullOrEmpty(Environment.GetEnvironmentVariable("UOX_NO_FORCE_VULKAN"));
            var needsLibrary = sessionLibDir != libDir;
            var needsVulkan = forceVulkan && !onVulkan;
            // The Vulkan layer that enables timeline semaphores only acts when the device is created.
            var needsLayer = Environment.GetEnvironmentVariable("UOX_VK_TIMELINE") != "1";
            if (!needsLibrary && !needsVulkan && !needsLayer)
                return;
            if (SessionState.GetString(k_DeclinedKey, "") == libDir)
                return;

            string reason;
            if (string.IsNullOrEmpty(sessionLibDir))
                reason = $"OpenXR {version} wasn't set up when this editor session started.";
            else if (needsLibrary)
                reason = $"This session is using a different OpenXR plugin build than OpenXR {version} needs.";
            else if (needsVulkan)
                reason = "OpenXR on Linux needs the editor to run on Vulkan.";
            else
                reason = "This editor session started before the OpenXR fix for SteamVR was installed.";

            var restart = EditorUtility.DisplayDialog("Restart Unity for OpenXR",
                $"{reason}\n\nRestart the editor to enable OpenXR on Linux? Unity will ask you to save any unsaved changes first.",
                "Restart Now", "Later");
            if (!restart)
            {
                SessionState.SetString(k_DeclinedKey, libDir);
                Debug.Log("[unity-openxr-linux] OpenXR will be enabled the next time this project is opened.");
                return;
            }
            Restart(project, libDir, forceVulkan);
        }

        static void Restart(string project, string libDir, bool forceVulkan)
        {
            // The relaunched editor inherits this environment, whether or not Unity starts it
            // through the wrapper, so point it at the new build (dropping any older one).
            var versions = Path.Combine(s_Store, "v") + "/";
            var others = (Environment.GetEnvironmentVariable("LD_LIBRARY_PATH") ?? "")
                .Split(new[] { ':' }, StringSplitOptions.RemoveEmptyEntries)
                .Where(path => !path.StartsWith(versions, StringComparison.Ordinal));
            Environment.SetEnvironmentVariable("LD_LIBRARY_PATH", string.Join(":", new[] { libDir }.Concat(others)));
            Environment.SetEnvironmentVariable("UOX_SESSION_LIBDIR", libDir);
            Environment.SetEnvironmentVariable("UOX_VK_TIMELINE", "1");

            if (forceVulkan)
                EditorApplication.OpenProject(project, "-force-vulkan");
            else
                EditorApplication.OpenProject(project);
        }

        static string Quote(string arg) => "\"" + arg.Replace("\\", "\\\\").Replace("\"", "\\\"") + "\"";
    }
}
#endif
