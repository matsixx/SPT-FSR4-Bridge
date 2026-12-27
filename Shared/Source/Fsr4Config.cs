// FSR4 Bridge - AMD FSR4 for Single Player Tarkov
// Copyright (C) 2026 matsix
//
// This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public
// License version 3 as published by the Free Software Foundation. It is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
// See LICENSE.txt for the full license, or <https://www.gnu.org/licenses/>.

using BepInEx;
using BepInEx.Configuration;
using System;
using System.Collections.Generic;

namespace FSR4Bridge.Source
{
    internal sealed class ConfigurationManagerAttributes
    {
        public int? Order;
        public bool? IsAdvanced;
        public bool? Browsable;
    }

    public enum EUpscaler { FSR4, FSR3_1 }

    internal static partial class Fsr4Config
    {
        public static ConfigEntry<EUpscaler> Upscaler;
        public static ConfigEntry<bool>      Enabled;
        public static ConfigEntry<string>    Model;   // null = this card's models are not known
        public static ConfigEntry<float>     Sharpness;
        public static ConfigEntry<float>     JitterScale;
        public static ConfigEntry<bool>      DepthInfinite;
        public static ConfigEntry<bool>      ReactiveMask;
        public static ConfigEntry<bool>      NativeAA;

        public static ConfigEntry<bool>      FrameGeneration;
        public static ConfigEntry<bool>      FgAsyncCompute;
        public static ConfigEntry<bool>      FgUiProtection;
        public static ConfigEntry<bool>      FgDebugTearLines;
        public static ConfigEntry<bool>      FgDebugView;
        public static ConfigEntry<bool>      FgRightHandedCamera;

        // Read as text by the preloader (Preloader/Shared/FgPreloader.cs) before BepInEx binds anything: keep both in step.
        public const string FrameGenerationSection = "Frame Generation";
        public const string FrameGenerationKey     = "Enable Frame Generation";

        public static ConfigEntry<bool>      DebugLog;
        public static ConfigEntry<bool>      MvJitterCancel;
        public static ConfigEntry<bool>      FlipJitterX;
        public static ConfigEntry<bool>      FlipJitterY;

        // By their number in the native side (Fsr4Model)
        private static readonly string[] ModelNames = { "Automatic", "FP8", "INT8", "INT8 Lite" };
        public static int ModelNumber => Model == null ? 0 : Math.Max(0, Array.IndexOf(ModelNames, Model.Value));

        private static ConfigDescription Ordered(string desc, int order, AcceptableValueBase range = null)
        {
            return new ConfigDescription(desc, range, new ConfigurationManagerAttributes { Order = order });
        }

        private static ConfigDescription Advanced(string desc, int order = 0, AcceptableValueBase range = null)
        {
            return new ConfigDescription(desc, range, new ConfigurationManagerAttributes { Order = order, IsAdvanced = true });
        }

        // 4.1 only (SPT41/Source/Fsr4Config.Vr.cs)
        static partial void BindOfxr(ConfigFile config);
        static partial void BindVrDebug(ConfigFile config);

        public static void Bind(ConfigFile config)
        {
            string currentVersion = MetadataHelper.GetMetadata(typeof(Plugin)).Version.ToString();
            var version = config.Bind("Internal", "ConfigVersion", "", "Do not modify");
            if (version == null || version.Value != currentVersion)
            {
                config.Clear();
                System.IO.File.WriteAllText(config.ConfigFilePath, "");
                config.Reload();
                version = config.Bind("Internal", "ConfigVersion", currentVersion, "Do not modify");
                version.Value = currentVersion;
                config.Save();
                Plugin.MyLog.LogInfo($"Config reset for version {currentVersion}");
            }

            Upscaler = config.Bind("FSR4", "Upscaler", EUpscaler.FSR4,
                Ordered("Choose which upscaler you would like to use, 3.1.x will use your current default in Adrenalin.", 5));

            Enabled = config.Bind("FSR4", "Enable FSR4", true,
                Ordered("Enables FSR4, if this is disabled, the game will switch back to base FSR3.0", 4));

            Sharpness = config.Bind("FSR4", "Sharpness", 0.5f,
                Ordered("RCAS sharpening applied after upscaling.", 2, new AcceptableValueRange<float>(0f, 1f)));

            JitterScale = config.Bind("FSR4", "Jitter Scale", 1.0f,
                Ordered("Multiplier on the camera jitter fed to FSR. Leave at 1.0 unless the image is soft " +
                    "(temporal detail never builds up) — then try 0.5 or 2.0.", 1,
                    new AcceptableValueRange<float>(0.1f, 4f)));

            NativeAA = config.Bind("FSR4", "Native AA", false,
                Ordered("Render at native resolution and use FSR4 for AA", 0));

            BindOfxr(config);

            FrameGeneration = config.Bind(FrameGenerationSection, FrameGenerationKey, false,
                Ordered("AMD FSR frame generation: a generated frame between every two the game renders. Needs Enable FSR4. " +
                    "Can be switched on and off while you play; the very first time the game may stand still for a few seconds. Needs the game in Borderless or Windowed. " +
                    "Flatscreen only: it stays off with SPT-VR installed.", 2));

            FgAsyncCompute = config.Bind(FrameGenerationSection, "Async Compute", false,
                Ordered("Generate frames on the graphics card's compute queue, alongside the next frame. Can be faster; " +
                    "uses a little more video memory.", 1));

            FgUiProtection = config.Bind(FrameGenerationSection, "Keep UI Out Of Generated Frames", true,
                Advanced("Copies each frame before the UI is drawn, so the HUD, menus and inventory are not warped in " +
                    "generated frames. Only works when the game resolution matches the window's, and not with HDRSix's HDR " +
                    "output on (the frame becomes HDR after the copy is taken).", 0));

            FgDebugTearLines = config.Bind(FrameGenerationSection, "Debug Tear Lines", false,
                Advanced("Draws coloured bars at the left and right edges of generated frames: shows they reach the screen.", -1));

            FgDebugView = config.Bind(FrameGenerationSection, "Debug View", false,
                Advanced("Shows only generated frames, with AMD's debug overlay.", -2));

            FgRightHandedCamera = config.Bind(FrameGenerationSection, "Right Handed Camera", false,
                Advanced("A/B test: gives AMD the camera mirrored front to back (right-handed, like AMD's sample) instead of " +
                    "Unity's left-handed axes. Try both if moving smears more than standing still. Applies at once.", -3));

            DepthInfinite = config.Bind("Debug", "Depth Infinite Far Plane", true,
                Advanced("This tells FSR the far plane is at infinity — fixes edge shimmer on objects silhouette"));

            ReactiveMask = config.Bind("Debug", "Reactive Mask", true,
                Advanced("Auto-generate a reactive mask each frame (captures the opaque-only color and compares) " +
                "Can improve clarity over moving particles and edges"));

            DebugLog = config.Bind("Debug", "Debug Log", false,
                Advanced("Log per-frame FSR jitter/sizes to the BepInEx console."));

            BindVrDebug(config);

            MvJitterCancel = config.Bind("Debug", "MV Jitter Cancellation", false,
                Advanced("Experiment: tell FSR the motion vectors already contain the jitter (it subtracts it). "));

            // New key names: the old "VR Only" flips used a different base convention, so their saved values
            // must not carry over.
            FlipJitterX = config.Bind("Debug", "Jitter Flip X", false,
                Advanced("Flips the jitter fed to FSR on the X axis (off = the game's own FSR3 convention)"));

            FlipJitterY = config.Bind("Debug", "Jitter Flip Y", false,
                Advanced("Flips the jitter fed to FSR on the Y axis (off = the game's own FSR3 convention)"));
        }

        // Lists only what this graphics card runs, and is hidden when that leaves nothing to choose.
        public static void BindModel(ConfigFile config)
        {
            if (!Fsr4Bridge.FindModels(out int models, out int ownModel))
                return;

            var choices = new List<string> { ModelNames[0] };
            for (int number = 1; number < ModelNames.Length; number++)
            {
                if ((models & (1 << number)) != 0)
                    choices.Add(ModelNames[number]);
            }
            string runs = string.Join(", ", choices.GetRange(1, choices.Count - 1));
            Plugin.MyLog.LogInfo(models == 0
                ? "[FSR4] No FSR4 model runs on this graphics card: AMD's FSR 3 is used."
                : $"[FSR4] FSR4 models this graphics card runs: {runs}. AMD picks {ModelNames[ownModel]} for it.");

            string description = "Which of AMD's FSR4 models draws. Automatic = the one AMD picks for your graphics card" +
                (models == 0 ? "" : $" ({ModelNames[ownModel]})") + ". Only models your card can run are listed. A lower one is usually " +
                "a little less sharp and not always faster. Changes apply at once, with a short hitch.";
            var attributes = new ConfigurationManagerAttributes { Order = 3, Browsable = choices.Count > 2 };

            // Bound without the list first: BepInEx replaces a saved value that is not in it without a word
            var definition = new ConfigDefinition("FSR4", "FSR4 Model");
            string saved = config.Bind(definition, ModelNames[0]).Value;
            config.Remove(definition);
            Model = config.Bind(definition, ModelNames[0],
                new ConfigDescription(description, new AcceptableValueList<string>(choices.ToArray()), attributes));

            string known = choices.Find(name => string.Equals(name, saved, StringComparison.OrdinalIgnoreCase));
            if (known != null)
                Model.Value = known;
            else
                Plugin.MyLog.LogWarning($"[FSR4] The saved FSR4 Model \"{saved}\" does not run on this graphics card: set to {ModelNames[0]}.");
        }
    }
}
