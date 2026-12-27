// FSR4 Bridge - AMD FSR4 for Single Player Tarkov
// Copyright (C) 2026 matsix
//
// This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public
// License version 3 as published by the Free Software Foundation. It is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
// See LICENSE.txt for the full license, or <https://www.gnu.org/licenses/>.

using BepInEx;
using BepInEx.Unity.IL2CPP;
using FSR4Bridge.Patches;
using FSR4Bridge.Source;
using System;
using UnityEngine;

namespace FSR4Bridge
{
    [BepInPlugin("com.matsix.fsr4bridge", "FSR4 Bridge", ModVersion.Text)]
    public partial class Plugin : BasePlugin
    {
        public override void Load()
        {
            MyLog = Log;
            Fsr4Config.Bind(Config);

            new Fsr4RenderPatch().Enable();
            new Fsr4NativeAAPatch().Enable();
            new UpscalerOwnerPatch().Enable();
            new RendererDisposePatch().Enable();
            AddComponent<Fsr4Updater>();
            FollowSettings();

            // Native AA only counts while FSR4 is on
            Fsr4Config.Enabled.SettingChanged += (_, __) =>
            {
                if (Fsr4Config.NativeAA.Value)
                    Fsr4NativeAAPatch.ReapplyOnToggle();
            };

            MyLog.LogInfo("FSR4Bridge loaded — select an FSR3 mode in Graphics settings and toggle 'Enable FSR4' in the config.");
        }
    }

    internal class Fsr4Updater : MonoBehaviour
    {
        public Fsr4Updater(IntPtr pointer) : base(pointer)
        {
        }

        private void Update()
        {
            Fsr4Bridge.IdleTick();
        }
    }
}
