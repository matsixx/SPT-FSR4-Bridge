// FSR4 Bridge - AMD FSR4 for Single Player Tarkov
// Copyright (C) 2026 matsix
//
// This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public
// License version 3 as published by the Free Software Foundation. It is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
// See LICENSE.txt for the full license, or <https://www.gnu.org/licenses/>.

using BepInEx.Preloader.Core.Patching;

namespace FSR4Bridge.Preloader
{
    [PatcherPluginInfo("com.matsix.fsr4bridge.preloader", "FSR4 Bridge Preloader", ModVersion.Text)]
    public partial class FgPreloader : BasePatcher
    {
        public override void Initialize()
        {
            Start(Log);
        }
    }
}
