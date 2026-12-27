// FSR4 Bridge - AMD FSR4 for Single Player Tarkov
// Copyright (C) 2026 matsix
//
// This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public
// License version 3 as published by the Free Software Foundation. It is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
// See LICENSE.txt for the full license, or <https://www.gnu.org/licenses/>.

using BepInEx.Logging;
using FSR4Bridge.Patches;
using FSR4Bridge.Source;

namespace FSR4Bridge
{
    public partial class Plugin
    {
        public static ManualLogSource MyLog;

        // After the patches
        private void FollowSettings()
        {
            // Free the FFX contexts + VRAM when the user turns FSR4 off mid-session (they lazily
            // rebuild if re-enabled; kept alive across renderer refreshes otherwise).
            Fsr4Config.Enabled.SettingChanged += (_, __) =>
            {
                if (!Fsr4Config.Enabled.Value)
                    Fsr4Bridge.InvalidateContexts();
            };

            // Apply Native AA live (the game only sets its render scale on a quality-setting change otherwise).
            Fsr4Config.NativeAA.SettingChanged += (_, __) => Fsr4NativeAAPatch.ReapplyOnToggle();

            Fsr4Config.FrameGeneration.SettingChanged += (_, __) => Fsr4Bridge.OnFrameGenerationToggled();
            Fsr4Bridge.ReportFrameGeneration();   // before anything here loads the native bridge
            Fsr4Config.BindModel(Config);
        }
    }
}
