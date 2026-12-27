// FSR4 Bridge - AMD FSR4 for Single Player Tarkov
// Copyright (C) 2026 matsix
//
// This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public
// License version 3 as published by the Free Software Foundation. It is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
// See LICENSE.txt for the full license, or <https://www.gnu.org/licenses/>.

using System;
using System.Collections.Generic;
using System.IO;
using System.Runtime.InteropServices;
using BepInEx;
using BepInEx.Logging;

namespace FSR4Bridge.Preloader
{
    // AMD's frame generation has to own the game window's swap chain, which Unity creates before any plugin loads.
    // BepInEx runs preloader patchers before that, so when frame generation is on in FSR4
    // Bridge's config this loads FSR4Native.dll and lets it hook the swap chain's creation. It patches no assembly.
    public partial class FgPreloader
    {
        // FSR4 Bridge's config, read as text: BepInEx binds it only when the plugin loads. Keep in step with Fsr4Config.
        private const string ConfigFileName         = "com.matsix.fsr4bridge.cfg";
        private const string FrameGenerationSection = "Frame Generation";
        private const string FrameGenerationKey     = "Enable Frame Generation";
        private const string Fsr4Section            = "FSR4";
        private const string Fsr4Key                = "Enable FSR4";

        private const int FG_WAITING = 1;   // FgStateCode in native/FrameGeneration.inl

        [DllImport("kernel32", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern IntPtr LoadLibrary(string path);

        [DllImport("kernel32", CharSet = CharSet.Ansi, SetLastError = true)]
        private static extern IntPtr GetProcAddress(IntPtr module, string name);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl, CharSet = CharSet.Unicode)]
        private delegate int InstallFunction(string ffxDllDir);

        private static void Start(ManualLogSource log)
        {
            try
            {
                Run(log);
            }
            catch (Exception ex)
            {
                log.LogError($"Frame generation not started: {ex}");
            }
        }

        private static void Run(ManualLogSource log)
        {
            Dictionary<string, string> config = ReadConfig(Path.Combine(Paths.ConfigPath, ConfigFileName));
            if (!IsOn(config, FrameGenerationSection, FrameGenerationKey, false))
                return;   // off (the default): nothing is loaded, the game starts as without frame generation
            if (!IsOn(config, Fsr4Section, Fsr4Key, true))
            {
                log.LogInfo("Frame generation is on but Enable FSR4 is off: not started (it works from FSR4's inputs).");
                return;
            }
            string commandLine = Environment.CommandLine.ToLowerInvariant();
            if (commandLine.Contains("-batchmode") || commandLine.Contains("-nographics"))
                return;
            if (PluginInstalled("SPT-VR.dll"))
            {
                log.LogInfo("SPT-VR is installed: frame generation stays off (flatscreen only).");
                return;
            }

            string nativeDir = FindNativeFolder();
            if (nativeDir == null)
            {
                log.LogWarning("FSR4Native.dll not found next to FSR4Bridge.dll: frame generation not started.");
                return;
            }
            IntPtr module = LoadLibrary(Path.Combine(nativeDir, "FSR4Native.dll"));
            if (module == IntPtr.Zero)
            {
                log.LogError($"Loading FSR4Native.dll failed (error {Marshal.GetLastWin32Error()}): frame generation not started.");
                return;
            }
            IntPtr install = GetProcAddress(module, "Fsr4FgInstall");
            if (install == IntPtr.Zero)
            {
                log.LogError("This FSR4Native.dll has no frame generation (an older build?): not started.");
                return;
            }
            var installFunction = (InstallFunction)Marshal.GetDelegateForFunctionPointer(install, typeof(InstallFunction));
            int state = installFunction(nativeDir);
            if (state == FG_WAITING)
                log.LogInfo("Frame generation installed: it takes over the game's swap chain when the window opens.");
            else
                log.LogWarning($"Frame generation could not be installed (state {state}): FSR4 Bridge's log says why.");
        }

        // section + "\n" + key -> value, as BepInEx writes them ("Key = value" under "[Section]")
        private static Dictionary<string, string> ReadConfig(string path)
        {
            var values = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
            if (!File.Exists(path))
                return values;
            string section = "";
            foreach (string rawLine in File.ReadAllLines(path))
            {
                string line = rawLine.Trim();
                if (line.Length == 0 || line[0] == '#')
                    continue;
                if (line[0] == '[' && line[line.Length - 1] == ']')
                {
                    section = line.Substring(1, line.Length - 2).Trim();
                    continue;
                }
                int equals = line.IndexOf('=');
                if (equals > 0)
                    values[section + "\n" + line.Substring(0, equals).Trim()] = line.Substring(equals + 1).Trim();
            }
            return values;
        }

        private static bool IsOn(Dictionary<string, string> config, string section, string key, bool missing)
        {
            if (!config.TryGetValue(section + "\n" + key, out string value))
                return missing;
            return string.Equals(value, "true", StringComparison.OrdinalIgnoreCase);
        }

        private static bool PluginInstalled(string fileName)
        {
            return Directory.GetFiles(Paths.PluginPath, fileName, SearchOption.AllDirectories).Length > 0;
        }

        private static string FindNativeFolder()
        {
            foreach (string plugin in Directory.GetFiles(Paths.PluginPath, "FSR4Bridge.dll", SearchOption.AllDirectories))
            {
                string nativeDir = Path.Combine(Path.GetDirectoryName(plugin), "native");
                if (File.Exists(Path.Combine(nativeDir, "FSR4Native.dll")))
                    return nativeDir;
            }
            return null;
        }
    }
}
