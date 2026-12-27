// FSR4 Bridge - AMD FSR4 for Single Player Tarkov
// Copyright (C) 2026 matsix
//
// This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public
// License version 3 as published by the Free Software Foundation. It is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
// See LICENSE.txt for the full license, or <https://www.gnu.org/licenses/>.

using FSR4Bridge.Source;
using HarmonyLib;
using SPT.Reflection.Patching;
using System;
using System.Reflection;

namespace FSR4Bridge.Patches
{
    // Native AA: the game only RUNS FSR when the render ratio is < 1 (SSState.UPSCALE); at
    // exactly 1.0, FSR never enables. So to run FSR just for AA, we force the ratio to just below
    // 1.0
    internal class Fsr4NativeAAPatch : ModulePatch
    {
        private const float NearNative = 0.99f;

        internal static SSAA LastSsaa;
        internal static float LastOriginalRatio = 1f;

        protected override MethodBase GetTargetMethod()
        {
            return AccessTools.Method(typeof(SSAA), "Switch", new Type[] { typeof(float) });
        }

        [PatchPrefix]
        private static void Prefix(SSAA __instance, ref float superSamplingRatio)
        {
            LastSsaa = __instance;

            if (superSamplingRatio > 0f && superSamplingRatio < 1f
                && Math.Abs(superSamplingRatio - NearNative) > 0.0001f)
                LastOriginalRatio = superSamplingRatio;

            if (!Fsr4Config.NativeAA.Value || Fsr4Bridge.SptVrPresent)
                return;

            // Only override an UPSCALING request (0 < r < 1) — leave native (1.0) and supersampling (>1) alone.
            if (superSamplingRatio > 0f && superSamplingRatio < 1f)
            {
                if (Fsr4Config.DebugLog.Value)
                    Plugin.MyLog.LogInfo($"[FSR4] Native AA: render ratio {superSamplingRatio:F3} -> {NearNative}");
                superSamplingRatio = NearNative;
            }
        }

        // Re-run the last Switch so the new toggle state takes effect without changing the quality setting.
        internal static void ReapplyOnToggle()
        {
            if (LastSsaa != null && LastOriginalRatio > 0f && LastOriginalRatio < 1f)
                LastSsaa.Switch(LastOriginalRatio);
        }
    }
}
