// FSR4 Bridge - AMD FSR4 for Single Player Tarkov
// Copyright (C) 2026 matsix
//
// This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public
// License version 3 as published by the Free Software Foundation. It is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
// See LICENSE.txt for the full license, or <https://www.gnu.org/licenses/>.

using BepInEx.Configuration;

namespace FSR4Bridge.Source
{
    // Values mirror OfxrMode in FSR4Native.cpp
    public enum EOfxrGuides { Off = 0, HeadsetImage = 1, UpscaledImage = 2 }

    internal static partial class Fsr4Config
    {
        public static ConfigEntry<EOfxrGuides> OfxrGuides;
        public static ConfigEntry<bool>      OfxrFlipMotionY;
        public static ConfigEntry<bool>      OfxrFlipMotionX;
        public static ConfigEntry<bool>      VrUseGameJitter;

        static partial void BindOfxr(ConfigFile config)
        {
            OfxrGuides = config.Bind("OFXR", "Frame Generation Motion Vectors", EOfxrGuides.HeadsetImage,
                Ordered("VR with OFXR-Bridge: gives its frame generation (Hybrid, FSR) the game's motion vectors and depth, " +
                    "as a DLSS game would. Nothing happens without OFXR, or on an NVIDIA GPU (DLSS gives them). " +
                    "HeadsetImage = matched to the image sent to the headset; UpscaledImage = to FSR4's output (try it if " +
                    "OFXR shows no vectors).", 2));

            OfxrFlipMotionY = config.Bind("OFXR", "Flip Vertical Motion", true,
                Ordered("On = the vertical direction the game gives DLSS (the opposite of FSR's). Turn it off and on while " +
                    "looking up and down: the setting with less smearing is right. Changes apply at once.", 1));

            OfxrFlipMotionX = config.Bind("OFXR", "Flip Horizontal Motion", false,
                Ordered("The same for left and right (off = the game's own direction for both DLSS and FSR).", 0));
        }

        static partial void BindVrDebug(ConfigFile config)
        {
            VrUseGameJitter = config.Bind("Debug", "VR Only - Disable jitter", false,
                Advanced("Feed FSR the game's TemporalAntialiasing.jitterPixelSpace which is zero'd in SPT-VR"));
        }
    }
}
