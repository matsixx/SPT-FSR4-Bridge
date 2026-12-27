// FSR4 Bridge - AMD FSR4 for Single Player Tarkov
// Copyright (C) 2026 matsix
//
// This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public
// License version 3 as published by the Free Software Foundation. It is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
// See LICENSE.txt for the full license, or <https://www.gnu.org/licenses/>.

using FSR4Bridge.Source;
using HarmonyLib;
using RenderStackStructure.FSR3;
using SPTushonka.Reflection.Patching;
using System;
using System.Collections.Generic;
using System.Reflection;
using UnityEngine;
using UnityEngine.Rendering;

namespace FSR4Bridge.Patches
{
    // The game's FSR3 step. Its upscaler records it into the camera's buffer before the camera draws, so ours is
    // recorded into the same buffers.
    internal class Fsr4RenderPatch : ModulePatch
    {
        // The game's FSR3 steps we draw for: one, or one for each of a headset's eyes
        private static readonly HashSet<IntPtr> _takenOver = new HashSet<IntPtr>();

        protected override MethodBase GetTargetMethod()
        {
            return AccessTools.Method(typeof(FSR3Wrapper), nameof(FSR3Wrapper.PrepareOutput));
        }

        [PatchPrefix]
        private static bool Prefix(FSR3Wrapper __instance, RenderTexture source, RenderTexture destination, Vector2 jitter,
                                   Camera mainCamera, bool opticOrCollimator, CommandBuffer externalCommandBuffer)
        {
            try
            {
                if (Fsr4Config.Enabled.Value
                    && Fsr4Bridge.Render(__instance, source, destination, jitter, mainCamera, opticOrCollimator, externalCommandBuffer))
                {
                    _takenOver.Add(__instance.Pointer);
                    return false;
                }
            }
            catch (Exception ex)
            {
                Fsr4Bridge.GiveUp($"error while recording: {ex}");
            }

            // The game records its two transparency captures only when it makes its textures: ours are in those buffers now.
            if (_takenOver.Remove(__instance.Pointer))
                __instance._bAfterAlphaSourceIsChanged = true;
            return true;
        }
    }
}
