// FSR4 Bridge - AMD FSR4 for Single Player Tarkov
// Copyright (C) 2026 matsix
//
// This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public
// License version 3 as published by the Free Software Foundation. It is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
// See LICENSE.txt for the full license, or <https://www.gnu.org/licenses/>.

using System;
using System.IO;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Text;
using UnityEngine;
using UnityEngine.Rendering;

namespace FSR4Bridge.Source
{
    // The native side, AMD's frame generation and what FSR is told about a frame. Taking the game's frame itself:
    // Fsr4Bridge.Frame.cs in SPT41 and SPT50.
    internal static partial class Fsr4Bridge
    {
        private const string DLL = "FSR4Native";

        // ---- context flag bits (mirror Fsr4Flags in the native side) --------------------------
        private const int FSR4F_HDR            = 1 << 0;
        private const int FSR4F_DEPTH_INVERTED = 1 << 1;
        private const int FSR4F_DEPTH_INFINITE = 1 << 2;
        private const int FSR4F_AUTO_EXPOSURE  = 1 << 3;
        private const int FSR4F_DEBUG_CHECKING = 1 << 4;
        private const int FSR4F_DYNAMIC_RES    = 1 << 5;
        private const int FSR4F_PREFER_FSR4    = 1 << 6;
        private const int FSR4F_RESET          = 1 << 7;
        private const int FSR4F_MV_JITTER_CANCEL = 1 << 8;
        private const int FSR4F_REACTIVE       = 1 << 9;
        private const int FSR4F_MODEL_FIX      = 1 << 10;
        private const int FSR4F_OPTIC          = 1 << 11;
        private const int FSR4F_OFXR_EYE       = 1 << 12;
        private const int FSR4F_FRAMEGEN       = 1 << 13;
        private const int FSR4F_MODEL_SHIFT    = 14;       // two bits: Fsr4Config.ModelNumber

        // AMD frame generation (native FrameGeneration.inl). The preloader installs it before the game's window
        // exists; from here it only gets each frame's camera, the HUD-less event and the options.
        private const int FG_NOT_INSTALLED = 0, FG_ACTIVE = 2;   // FgStateCode
        private static bool _fgInstalled;    // the preloader ran
        private static bool _fgReportDue;    // switched on or off, and the log does not say yet how that went
        private static bool _fgExclusiveReported;
        private static int _fgResizeTries, _fgNextResizeFrame;
        private static IntPtr _fgHudlessFunc = IntPtr.Zero;
        private static CommandBuffer _fgHudlessCmd;
        private static Camera _fgHudlessCam;
        private static int _fgOptionsSent = -1;
        private static readonly float[] _fgCamera = new float[12];
        private static readonly ulong[] _fgStats = new ulong[5];
        private static int _fgStatsFrame;

        private static bool _triedInit;
        private static bool _initOk;
        private static bool _permaFail;
        private const int FSR4_DEVICE_LOST = 9;   // recoverable status (native rebuilds its device + retries)
        private static int _deviceLostRetries;
        private static IntPtr _renderEventFunc = IntPtr.Zero;

        // Main-thread cost profiler (Debug Log only): recording a frame runs on the MAIN thread, and its waits for the render
        // thread (GetNativeTexturePtr) do not show in the native render-thread phase profiler.
        private static readonly System.Diagnostics.Stopwatch _mainSw = new System.Diagnostics.Stopwatch();
        private static double _mainAccumMs;
        private static int _mainSamples;

        private static int _debugLogsLeft = 8;
        private static bool _prevDebugLog;
        private static int _lastRW, _lastRH, _lastOW, _lastOH;
        private static float _lastResLogTime = -999f;

        // -------------------------------------------------------------------------------------------
        // P/Invoke surface (matches native FSR4Bridge.cpp exports)
        // -------------------------------------------------------------------------------------------
        [DllImport(DLL, CharSet = CharSet.Unicode, CallingConvention = CallingConvention.Cdecl)]
        private static extern int Fsr4Init(string ffxDllDir);

        [DllImport(DLL, CallingConvention = CallingConvention.Cdecl)]
        private static extern void Fsr4SetEyeFrameParams(
            int eye, int slot,
            IntPtr colorTex, IntPtr depthTex, IntPtr mvecTex, IntPtr outTex, IntPtr opaqueTex, IntPtr afterAlphaTex,
            int renderW, int renderH, int outW, int outH,
            float jitterX, float jitterY, float mvScaleX, float mvScaleY,
            float camNear, float camFar, float fovY,
            float dtMs, float sharpness, int flags);

        [DllImport(DLL, CallingConvention = CallingConvention.Cdecl)]
        private static extern IntPtr Fsr4GetRenderEventFunc();

        [DllImport(DLL, CallingConvention = CallingConvention.Cdecl)]
        private static extern int Fsr4GetStatus();

        [DllImport(DLL, CallingConvention = CallingConvention.Cdecl)]
        private static extern int Fsr4FindModels(int vendorId, int deviceId, out int ownModel);

        // byte[] instead of StringBuilder: StringBuilder marshaling allocates a native buffer and
        // copies both ways on EVERY call; a byte[] pins in place (zero allocation). Same char* ABI.
        [DllImport(DLL, CallingConvention = CallingConvention.Cdecl)]
        private static extern int Fsr4GetActiveVersion(byte[] buf, int cap);

        [DllImport(DLL, CallingConvention = CallingConvention.Cdecl)]
        private static extern int Fsr4PopLogLine(byte[] buf, int cap);

        [DllImport(DLL, CallingConvention = CallingConvention.Cdecl)]
        private static extern void Fsr4InvalidateContexts();

        [DllImport(DLL, CallingConvention = CallingConvention.Cdecl)]
        private static extern void Fsr4SetVerbose(int on);

        [DllImport(DLL, CallingConvention = CallingConvention.Cdecl)]
        private static extern int Fsr4FgGetState();

        [DllImport(DLL, CallingConvention = CallingConvention.Cdecl)]
        private static extern int Fsr4FgResizeNeeded();

        [DllImport(DLL, CallingConvention = CallingConvention.Cdecl)]
        private static extern void Fsr4FgSetOptions(int enabled, int asyncCompute, int uiProtection, int debugFlags);

        [DllImport(DLL, CallingConvention = CallingConvention.Cdecl)]
        private static extern void Fsr4FgSetCamera(int slot, float[] camera);

        [DllImport(DLL, CallingConvention = CallingConvention.Cdecl)]
        private static extern IntPtr Fsr4FgGetHudlessEventFunc();

        [DllImport(DLL, CallingConvention = CallingConvention.Cdecl)]
        private static extern int Fsr4FgGetStats(ulong[] stats, int count);

        [DllImport("kernel32", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern IntPtr LoadLibrary(string path);

        [DllImport("kernel32", CharSet = CharSet.Unicode)]
        private static extern IntPtr GetModuleHandle(string name);

        // -------------------------------------------------------------------------------------------
        private static bool TryInit()
        {
            if (_triedInit)
                return _initOk;
            _triedInit = true;

            try
            {
                string modDir = Path.GetDirectoryName(Assembly.GetExecutingAssembly().Location);
                string nativeDir = Path.Combine(modDir, "native");
                string nativePath = Path.Combine(nativeDir, DLL + ".dll");

                if (!File.Exists(nativePath))
                {
                    Plugin.MyLog.LogWarning($"[FSR4] {DLL}.dll not found at {nativePath} — FSR4 unavailable.");
                    return false;
                }

                if (LoadLibrary(nativePath) == IntPtr.Zero)
                {
                    Plugin.MyLog.LogError($"[FSR4] LoadLibrary failed for {nativePath} (err {Marshal.GetLastWin32Error()})");
                    return false;
                }

                Fsr4SetVerbose(Fsr4Config.DebugLog.Value ? 1 : 0);   // route native spam through Debug Log (off by default)
                int rc = Fsr4Init(nativeDir);
                DrainLog();
                if (rc != 0)
                {
                    Plugin.MyLog.LogWarning($"[FSR4] native init returned {rc} — FSR4 unavailable.");
                    return false;
                }

                _renderEventFunc = Fsr4GetRenderEventFunc();
                OnNativeLoaded();
                _fgHudlessFunc = Fsr4FgGetHudlessEventFunc();
                _initOk = _renderEventFunc != IntPtr.Zero;
                if (_initOk)
                    Plugin.MyLog.LogInfo("[FSR4] native bridge loaded.");
                return _initOk;
            }
            catch (Exception ex)
            {
                Plugin.MyLog.LogError($"[FSR4] init exception: {ex}");
                return false;
            }
        }

        // Which FSR4 models this graphics card runs, as bits (1 << number), and the one AMD picks for it. False = not known.
        // Takes a moment (0.3 to 0.5 s on an RX 9070 XT): at the game's start only.
        public static bool FindModels(out int models, out int ownModel)
        {
            const int AmdVendorId = 0x1002;
            models = 0;
            ownModel = 0;
            if (SystemInfo.graphicsDeviceType != GraphicsDeviceType.Direct3D11)
                return false;   // a headless client
            int vendorId = SystemInfo.graphicsDeviceVendorID;
            if (vendorId != AmdVendorId)
                return vendorId != 0;
            if (!TryInit())
                return false;
            try
            {
                models = Fsr4FindModels(vendorId, SystemInfo.graphicsDeviceID, out ownModel);
            }
            catch (Exception ex)
            {
                Plugin.MyLog.LogWarning($"[FSR4] could not look which FSR4 models this graphics card runs: {ex.Message}");
                return false;
            }
            DrainLog();
            return models >= 0;
        }

        // Both 4.1 only: the event for OFXR-Bridge, and taking its captures off the cameras
        static partial void OnNativeLoaded();
        static partial void StopCaptures();

        public static void InvalidateContexts()
        {
            _permaFail = false;
            ForgetFrame();
            if (_initOk)
            {
                try { Fsr4InvalidateContexts(); } catch { }
                DrainLog();
            }
        }

        private static bool FgWanted => Fsr4Config.FrameGeneration.Value && Fsr4Config.Enabled.Value;
        private static bool FgActive => _fgInstalled && Fsr4FgGetState() == FG_ACTIVE;

        // When the plugin loads: the preloader loaded the native bridge and the game's window exists by now, so whether frame
        // generation took its place there is known (and its log lines are waiting).
        public static void ReportFrameGeneration()
        {
            try
            {
                _fgInstalled = GetModuleHandle(DLL + ".dll") != IntPtr.Zero && Fsr4FgGetState() != FG_NOT_INSTALLED;
                if (_fgInstalled)
                    DrainLog();
                if (FgActive)
                    Plugin.MyLog.LogInfo("[FSR4] Frame generation ready: it runs on frames FSR4 upscales.");
                else if (FgWanted && !_fgInstalled)
                    WarnFrameGenerationMissing();
            }
            catch (Exception ex)
            {
                _fgInstalled = false;
                Plugin.MyLog.LogWarning($"[FSR4] frame generation unavailable: {ex.Message}");
            }
        }

        private static void WarnFrameGenerationMissing()
        {
            Plugin.MyLog.LogWarning(_fgInstalled
                ? "[FSR4] Frame generation could not start (the lines above say why)."
                : "[FSR4] Frame generation is on but can't run in this session: it needs BepInEx/patchers/FSR4Bridge.Preloader.dll, " +
                  "and it stays off with SPT-VR installed.");
        }

        public static void OnFrameGenerationToggled()
        {
            if (!Fsr4Config.FrameGeneration.Value)
                return;
            if (!Fsr4Config.Enabled.Value)
                Plugin.MyLog.LogInfo("[FSR4] Frame generation works from FSR4's inputs: it starts when Enable FSR4 is on.");
            else if (!_fgInstalled)
                WarnFrameGenerationMissing();
        }

        // Every frame, menus too. Switching frame generation on or off swaps what is behind the game's swap chain, which only
        // works while Unity resizes it: setting the resolution it already has makes it do that.
        private static void FollowFrameGeneration()
        {
            if (!_fgInstalled)
                return;
            SendFgOptions();
            bool exclusive = Screen.fullScreenMode == FullScreenMode.ExclusiveFullScreen;
            if (exclusive && FgWanted && !_fgExclusiveReported)
            {
                _fgExclusiveReported = true;
                Plugin.MyLog.LogInfo("[FSR4] Frame generation waits: it needs the game in Borderless or Windowed, not in exclusive full screen.");
            }
            if (Fsr4FgResizeNeeded() == 0)
            {
                if (!_fgReportDue)
                    return;
                _fgReportDue = false;
                DrainLog();
                if (FgWanted && !FgActive)
                    WarnFrameGenerationMissing();
                return;
            }
            if (exclusive || Time.frameCount < _fgNextResizeFrame)
                return;
            _fgNextResizeFrame = Time.frameCount + 60;
            if (++_fgResizeTries <= 3)
                Screen.SetResolution(Screen.width, Screen.height, Screen.fullScreenMode);
            else if (_fgResizeTries == 4)
                Plugin.MyLog.LogWarning("[FSR4] Frame generation did not switch: change the game's resolution once, or restart the game.");
        }

        private static void SendFgOptions()
        {
            int debugFlags = (Fsr4Config.FgDebugTearLines.Value ? 1 : 0)   // FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_TEAR_LINES
                           | (Fsr4Config.FgDebugView.Value ? 4 : 0);        // FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_VIEW
            int options = (FgWanted ? 1 : 0) | (Fsr4Config.FgAsyncCompute.Value ? 2 : 0)
                        | (Fsr4Config.FgUiProtection.Value ? 4 : 0) | (debugFlags << 3);
            if (options == _fgOptionsSent)
                return;
            _fgOptionsSent = options;
            _fgResizeTries = 0;
            _fgReportDue = true;
            Fsr4FgSetOptions(FgWanted ? 1 : 0, Fsr4Config.FgAsyncCompute.Value ? 1 : 0, Fsr4Config.FgUiProtection.Value ? 1 : 0, debugFlags);
        }

        // The flatscreen camera's world pose for this frame's prepare (AMD's camera info)
        private static void SendFgCamera(Camera cam, int slot)
        {
            Transform t = cam.transform;
            Vector3 position = t.position, up = t.up, right = t.right, forward = t.forward;
            if (Fsr4Config.FgRightHandedCamera.Value)
            {
                // the world mirrored along z: a right-handed frame, positions and directions alike
                position.z = -position.z; up.z = -up.z; right.z = -right.z; forward.z = -forward.z;
            }
            _fgCamera[0] = position.x; _fgCamera[1]  = position.y; _fgCamera[2]  = position.z;
            _fgCamera[3] = up.x;       _fgCamera[4]  = up.y;       _fgCamera[5]  = up.z;
            _fgCamera[6] = right.x;    _fgCamera[7]  = right.y;    _fgCamera[8]  = right.z;
            _fgCamera[9] = forward.x;  _fgCamera[10] = forward.y;  _fgCamera[11] = forward.z;
            Fsr4FgSetCamera(slot, _fgCamera);
        }

        // The HUD-less copy at the end of the camera (null = none): the native side copies the bound target, so the
        // buffer binds the camera's target first.
        private static void AttachFgHudless(Camera wanted)
        {
            if (wanted == _fgHudlessCam && wanted != null)
                return;
            if (_fgHudlessCam != null && _fgHudlessCmd != null)
                _fgHudlessCam.RemoveCommandBuffer(CameraEvent.AfterEverything, _fgHudlessCmd);
            _fgHudlessCam = null;
            if (wanted == null || _fgHudlessFunc == IntPtr.Zero)
                return;
            if (_fgHudlessCmd == null)
            {
                _fgHudlessCmd = new CommandBuffer { name = "FSR4 frame generation HUD-less" };
                _fgHudlessCmd.SetRenderTarget(BuiltinRenderTextureType.CameraTarget);
                _fgHudlessCmd.IssuePluginEvent(_fgHudlessFunc, 0);
            }
            wanted.AddCommandBuffer(CameraEvent.AfterEverything, _fgHudlessCmd);
            _fgHudlessCam = wanted;
        }

        private static void LogFgStats()
        {
            if (Time.frameCount - _fgStatsFrame < 600)
                return;
            _fgStatsFrame = Time.frameCount;
            if (Fsr4FgGetStats(_fgStats, _fgStats.Length) >= 5)
                Plugin.MyLog.LogInfo($"[FSR4] frame generation: {_fgStats[1]} of {_fgStats[0]} game frames had a generated frame " +
                    $"({_fgStats[4]} with the UI kept out){(_fgStats[2] != 0 ? ", generating" : ", not generating")}" +
                    $"{(_fgStats[3] != 0 ? ", crashed (off)" : "")}");
        }

        // Each frame from the flatscreen camera: returns the flags AMD frame generation adds (the native side prepares once
        // per frame).
        private static int PrepareFrameGeneration(Camera cam, int slot, bool dbg)
        {
            bool generate = FgWanted && FgActive;
            AttachFgHudless(generate && Fsr4Config.FgUiProtection.Value ? cam : null);
            if (!generate)
                return 0;
            SendFgCamera(cam, slot);
            if (dbg) LogFgStats();
            return FSR4F_FRAMEGEN;
        }

        // The native status reflects the previous frame's async result: any hard error falls back to the game's shader FSR3
        // for the session, so we never leave a broken frame up. False = don't draw this frame.
        private static bool NativeReady(bool countLosses, out int status)
        {
            status = GetStatusSafe();
            if (status == FSR4_DEVICE_LOST)
            {
                // Recoverable: the D3D12 device was removed by a renderer refresh (SteamVR's dashboard lowers the game's
                // resolution in the background). KEEP calling so the native side rebuilds it on the next dispatch: usually
                // one glitch frame, then it recovers. Give up only if it never comes back.
                if (countLosses && ++_deviceLostRetries > 30)
                {
                    GiveUp("D3D12 device kept getting lost");
                    return false;
                }
                return true;
            }
            _deviceLostRetries = 0;
            if (status < 2)
                return true;
            GiveUp($"native status {status}");
            return false;
        }

        // Stops FSR4 for this session: the game's own FSR3 draws from here on.
        public static void GiveUp(string reason)
        {
            _permaFail = true;
            StopCaptures();
            Plugin.MyLog.LogWarning($"[FSR4] {reason} — falling back to in-engine FSR3 for this session.");
            DrainLog();
        }

        // Vertical FOV from the projection matrix (m11 = 1/tan(fovY/2)); near/far from the camera.
        private static void ReadCamera(Camera cam, out float fovY, out float near, out float far)
        {
            float m11 = cam.projectionMatrix.m11;
            if (Math.Abs(m11) < 1e-6f) m11 = 1f;
            fovY = 2f * (float)Math.Atan(1f / m11);
            near = cam.nearClipPlane;
            far  = cam.farClipPlane;
        }

        // FSR takes the NEGATED game jitter, as the game's own FSR3Wrapper feeds it (and SPT-VR's stereo FSR3). The flip
        // toggles A/B each axis against that.
        private static void FedJitter(Vector2 jitter, out float x, out float y)
        {
            float jScale = Fsr4Config.JitterScale.Value;
            x = -jitter.x * jScale * (Fsr4Config.FlipJitterX.Value ? -1f : 1f);
            y = -jitter.y * jScale * (Fsr4Config.FlipJitterY.Value ? -1f : 1f);
        }

        // Depth is reversed-Z + auto-exposure on. Without FSR4F_DYNAMIC_RES the context is sized to the real render res and
        // rebuilt on quality changes, so FSR4 selects the model for the actual ratio.
        private static int ContextFlags(RenderTextureFormat colorFormat)
        {
            int flags = FSR4F_DEPTH_INVERTED | FSR4F_AUTO_EXPOSURE | FSR4F_MODEL_FIX;
            if (Fsr4Config.DepthInfinite.Value)              flags |= FSR4F_DEPTH_INFINITE;
            if (IsHdrFormat(colorFormat))                    flags |= FSR4F_HDR;
            if (Fsr4Config.Upscaler.Value == EUpscaler.FSR4) flags |= FSR4F_PREFER_FSR4;
            if (Fsr4Config.MvJitterCancel.Value)             flags |= FSR4F_MV_JITTER_CANCEL;
            flags |= Fsr4Config.ModelNumber << FSR4F_MODEL_SHIFT;
            return flags;
        }

        // Debug Log toggles both the managed per-frame diagnostics AND the native per-texture spam. True = log this frame.
        private static bool FollowDebugLog(bool dbg)
        {
            if (dbg != _prevDebugLog)
            {
                if (dbg) _debugLogsLeft = 8;
                Fsr4SetVerbose(dbg ? 1 : 0);
                _prevDebugLog = dbg;
            }
            if (!dbg || _debugLogsLeft <= 0 || Time.frameCount % 89 != 0)
                return false;
            _debugLogsLeft--;
            return true;
        }

        // After each frame's event: the native log (it says which FSR and model draws) and the resolution when it changes.
        private static void Report(int renderW, int renderH, int outW, int outH, string where, bool dbg)
        {
            DrainLog();

            // One clean line whenever the resolution changes (quality change / Native AA toggle), throttled
            // (1s) so a transient render-size flip-flop can't spam.
            if ((renderW != _lastRW || renderH != _lastRH || outW != _lastOW || outH != _lastOH)
                && Time.realtimeSinceStartup - _lastResLogTime > 1f)
            {
                int length = Fsr4GetActiveVersion(_logBuf, _logBuf.Length);
                if (length > 0)   // nothing until the first upscaler exists
                {
                    _lastRW = renderW; _lastRH = renderH; _lastOW = outW; _lastOH = outH;
                    _lastResLogTime = Time.realtimeSinceStartup;
                    Plugin.MyLog.LogInfo($"[FSR4] {Encoding.UTF8.GetString(_logBuf, 0, length)}{where} — render {renderW}x{renderH} -> {outW}x{outH}");
                }
            }

            if (dbg)
            {
                _mainSw.Stop();
                _mainAccumMs += _mainSw.Elapsed.TotalMilliseconds;
                if (++_mainSamples >= 300)
                {
                    Plugin.MyLog.LogInfo($"[FSR4] main-thread cost avg over {_mainSamples} calls: {_mainAccumMs / _mainSamples:F3} ms");
                    _mainAccumMs = 0.0;
                    _mainSamples = 0;
                }
            }
        }

        private static bool NeedsRecreate(RenderTexture rt, int w, int h, RenderTextureFormat fmt)
        {
            return rt == null || rt.width != w || rt.height != h || rt.format != fmt || !rt.IsCreated();
        }

        private static void EnsureCopyRT(ref RenderTexture rt, ref IntPtr ptr, int w, int h, RenderTextureFormat fmt, string baseName,
                                         int eye, bool ptrRefetch = false)
        {
            if (!NeedsRecreate(rt, w, h, fmt))
            {
                if (ptrRefetch) ptr = rt.GetNativeTexturePtr();
                return;
            }
            if (rt != null)
            {
                if (rt.IsCreated()) rt.Release();
                UnityEngine.Object.Destroy(rt);
            }
            rt = new RenderTexture(w, h, 0, fmt, RenderTextureReadWrite.Linear)
            {
                name = eye >= 0 ? baseName + eye : baseName,
                hideFlags = HideFlags.DontUnloadUnusedAsset,   // 5.0 does not see references held by a plugin
                filterMode = FilterMode.Point,
                useMipMap = false,
                autoGenerateMips = false,
                anisoLevel = 0,
            };
            rt.Create();
            ptr = rt.GetNativeTexturePtr();   // waits for the render thread: only when something changed
        }

        private static bool IsHdrFormat(RenderTextureFormat fmt)
        {
            return fmt == RenderTextureFormat.ARGBHalf
                || fmt == RenderTextureFormat.ARGBFloat
                || fmt == RenderTextureFormat.RGB111110Float
                || fmt == RenderTextureFormat.DefaultHDR;
        }

        private static int GetStatusSafe()
        {
            try { return Fsr4GetStatus(); } catch { return 1; }
        }

        // Reused buffer: this runs every frame, and the old per-call StringBuilder(1024) + its
        // marshaling copies were steady Mono GC churn even with zero pending lines.
        private static readonly byte[] _logBuf = new byte[1024];

        private static void DrainLog()
        {
            try
            {
                int n, guard = 0;
                while ((n = Fsr4PopLogLine(_logBuf, _logBuf.Length)) > 0 && guard++ < 64)
                    Plugin.MyLog.LogInfo(Encoding.UTF8.GetString(_logBuf, 0, n));
            }
            catch { }
        }
    }
}
