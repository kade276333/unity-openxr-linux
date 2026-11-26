// Part of unity-openxr-linux. Installed into the Linux editor's built-in com.unity.modules.xr
// package (never into a project), next to the libUnityOpenXR.so stub.
//
// The OpenXR package refuses to start in Play mode when the active build target is Linux
// ("The only standalone targets supported are Windows x64 and OSX"). In an editor session that
// loaded the patched plugin, this relaxes that one rule for Play mode only, in memory. Building a
// Linux player still fails the rule, since there is still no Linux player plugin.
#if UNITY_EDITOR_LINUX
using System;
using System.Reflection;
using UnityEditor;

namespace UnityOpenXRLinux
{
    [InitializeOnLoad]
    static class LinuxTargetRule
    {
        const string k_RuleMessage = "The only standalone targets supported are Windows x64 and OSX";

        static LinuxTargetRule()
        {
            // Only when the editor wrapper loaded a plugin build; otherwise RestartPrompt offers a restart.
            if (string.IsNullOrEmpty(Environment.GetEnvironmentVariable("UOX_SESSION_LIBDIR")))
                return;

            var validation = Type.GetType("UnityEditor.XR.OpenXR.OpenXRProjectValidation, Unity.XR.OpenXR");
            var rules = validation?.GetField("BuiltinValidationRules", BindingFlags.NonPublic | BindingFlags.Static)
                ?.GetValue(null) as Array;
            if (rules == null)
                return;

            foreach (var rule in rules)
            {
                var message = rule?.GetType().GetField("message");
                var predicate = rule?.GetType().GetField("checkPredicate");
                if (!(message?.GetValue(rule) is string text) || !text.StartsWith(k_RuleMessage, StringComparison.Ordinal))
                    continue;
                if (!(predicate?.GetValue(rule) is Func<bool> original))
                    continue;
                predicate.SetValue(rule, (Func<bool>)(() => original() ||
                    (!BuildPipeline.isBuildingPlayer && EditorUserBuildSettings.activeBuildTarget == BuildTarget.StandaloneLinux64)));
            }
        }
    }
}
#endif
