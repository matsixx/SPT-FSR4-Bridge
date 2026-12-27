// FSR4 Bridge - AMD FSR4 for Single Player Tarkov
// Copyright (C) 2026 matsix
//
// This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public
// License version 3 as published by the Free Software Foundation. It is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
// See LICENSE.txt for the full license, or <https://www.gnu.org/licenses/>.

using BepInEx;
using BepInEx.Bootstrap;
using FSR4Bridge.Patches;
using FSR4Bridge.Source;

namespace FSR4Bridge
{
    [BepInDependency("com.matsix.sptvr", BepInDependency.DependencyFlags.SoftDependency)]
    [BepInPlugin("com.matsix.fsr4bridge", "FSR4 Bridge", ModVersion.Text)]
    public partial class Plugin : BaseUnityPlugin
    {
        private void Awake()
        {
            MyLog = Logger;
            Fsr4Config.Bind(Config);

            Fsr4Bridge.SptVrPresent = Chainloader.PluginInfos.ContainsKey("com.matsix.sptvr");
            if (Fsr4Bridge.SptVrPresent)
                MyLog.LogInfo("FSR4Bridge: SPT-VR detected — driving VR FSR4 as well as flatscreen.");

            new Fsr4RenderPatch().Enable();
            new Fsr4AfterTransparentPatch().Enable();
            new Fsr4NativeAAPatch().Enable();
            FollowSettings();

            MyLog.LogInfo("FSR4Bridge loaded — select an FSR mode in Graphics settings and toggle 'Enable FSR4' in the config.");
        }

        // Detaches the opaque-capture CommandBuffer when the bridge stops rendering (FSR off in game
        // settings, perma-fail, menus)
        private void Update()
        {
            Fsr4Bridge.IdleTick();
        }
    }
}
