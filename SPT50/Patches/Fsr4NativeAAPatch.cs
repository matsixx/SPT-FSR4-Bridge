// FSR4 Bridge - AMD FSR4 for Single Player Tarkov
// Copyright (C) 2026 matsix
//
// This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public
// License version 3 as published by the Free Software Foundation. It is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
// See LICENSE.txt for the full license, or <https://www.gnu.org/licenses/>.

using FSR4Bridge.Source;
using HarmonyLib;
using RenderStackStructure;
using RenderStackStructure.Core;
using RenderStackStructure.FSR3;
using SPTushonka.Reflection.Patching;
using System;
using System.Reflection;
using UnityEngine;

namespace FSR4Bridge.Patches
{
    // Native AA: the game's FSR3 upscaler reads its render scale from its settings asset once, when it is made.
    // The asset holds 1 only during that call, so the game's own quality modes stay as they are.
    internal class Fsr4NativeAAPatch : ModulePatch
    {
        // SPT-VR's own settings asset: its scale comes from the headset's Smoothing setting, which has a native step of its own
        private const string HeadsetSettingsName = "VR Eyes FSR 3";

        protected override MethodBase GetTargetMethod()
        {
            return AccessTools.Method(typeof(Fsr3Settings), nameof(Fsr3Settings.Create));
        }

        [PatchPrefix]
        private static void Prefix(Fsr3Settings __instance, out float __state)
        {
            __state = 0f;
            if (!Fsr4Config.NativeAA.Value || !Fsr4Config.Enabled.Value || __instance.name == HeadsetSettingsName)
                return;
            __state = __instance._scaleFactor;
            if (Fsr4Config.DebugLog.Value)
                Plugin.MyLog.LogInfo($"[FSR4] Native AA: render scale {__state:F3} -> 1");
            __instance._scaleFactor = 1f;
        }

        [PatchPostfix]
        private static void Postfix(Fsr3Settings __instance, float __state)
        {
            if (__state > 0f)
                __instance._scaleFactor = __state;
        }

        // Makes the game build its upscaler again, so the new toggle state takes effect without a quality change.
        internal static void ReapplyOnToggle()
        {
            CameraRenderer renderer = UpscalerOwnerPatch.Renderer;
            UpscalerSettings settings = UpscalerOwnerPatch.Settings;
            if (renderer != null && settings != null)
                renderer.SetUpscaler(settings);
        }
    }

    // Remembers which camera uses FSR3, and with which settings.
    internal class UpscalerOwnerPatch : ModulePatch
    {
        internal static CameraRenderer Renderer;
        internal static UpscalerSettings Settings;

        protected override MethodBase GetTargetMethod()
        {
            return AccessTools.Method(typeof(CameraRenderer), nameof(CameraRenderer.SetUpscaler));
        }

        [PatchPostfix]
        private static void Postfix(CameraRenderer __instance, UpscalerSettings upscalerSettings)
        {
            // SPT-VR makes the eyes' upscalers itself
            Camera camera = __instance.Camera;
            if (camera != null && Fsr4Bridge.HeadsetEye(camera) >= 0)
                return;
            bool usesFsr3 = __instance._upscaler?.TryCast<Fsr3Upscaler>() != null;
            if (usesFsr3)
            {
                Renderer = __instance;
                Settings = upscalerSettings;
            }
            else
            {
                Forget(__instance);
            }
        }

        internal static void Forget(CameraRenderer renderer)
        {
            if (Renderer == null || Renderer.Pointer != renderer.Pointer)
                return;
            Renderer = null;
            Settings = null;
        }
    }

    internal class RendererDisposePatch : ModulePatch
    {
        protected override MethodBase GetTargetMethod()
        {
            return AccessTools.Method(typeof(CameraRenderer), nameof(CameraRenderer.Dispose));
        }

        [PatchPrefix]
        private static void Prefix(CameraRenderer __instance)
        {
            UpscalerOwnerPatch.Forget(__instance);
        }
    }
}
