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
using UnityEngine;
using UnityEngine.Rendering;

namespace FSR4Bridge.Patches
{
    internal class Fsr4RenderPatch : ModulePatch
    {
        protected override MethodBase GetTargetMethod()
        {
            return AccessTools.Method(typeof(SSAAImpl), "TryRenderFSR3",
                new Type[] { typeof(RenderTexture), typeof(RenderTexture), typeof(CommandBuffer) });
        }

        private static SSAAImpl _lastImpl;
        private static Camera _lastCam;

        // High priority so we run BEFORE SPT-VR's own FSR3-wrapper prefix on this method. When we
        // handle the frame we return false; SPT-VR's prefix then sees __runOriginal == false and bails.
        [PatchPrefix]
        [HarmonyPriority(Priority.First)]
        static bool Prefix(SSAAImpl __instance, RenderTexture source, RenderTexture destination,
                           CommandBuffer externalCommandBuffer, ref bool __result, bool __runOriginal)
        {
            if (!__runOriginal)
                return false;

            if (Fsr4Config.Enabled.Value)
            {
                if (!ReferenceEquals(__instance, _lastImpl))
                {
                    _lastImpl = __instance;
                    _lastCam  = __instance.GetComponent<Camera>();
                }
                // Same scope test the game passes to its FSR3 wrapper (drives the reactive threshold).
                bool opticOrCollimator = __instance.OpticLensRenderer != null || __instance.CollimatorRenderer != null;
                if (Fsr4Bridge.RenderEye(source, destination, _lastCam, externalCommandBuffer, opticOrCollimator,
                                         Fsr4AfterTransparentPatch.Get(__instance)))
                {
                    __result = true;
                    return false;
                }
            }
            return true;
        }
    }
}
