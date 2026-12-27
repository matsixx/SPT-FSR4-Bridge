// FSR4 Bridge - AMD FSR4 for Single Player Tarkov
// Copyright (C) 2026 matsix
//
// This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public
// License version 3 as published by the Free Software Foundation. It is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
// See LICENSE.txt for the full license, or <https://www.gnu.org/licenses/>.

using System;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using UnityEngine;
using UnityEngine.Rendering;
using UnityEngine.Rendering.PostProcessing;

namespace FSR4Bridge.Source
{
    // 4.1: the frame as SSAAImpl.TryRenderFSR3 gives it, flatscreen and SPT-VR.
    internal static partial class Fsr4Bridge
    {
        // OFXR-Bridge frame generation: the native side hands each headset eye's motion vectors and depth to OFXR (through
        // the NGX stand-in it loads only while OFXR is running). HeadsetImage needs an event at the end of the eye's camera,
        // when its final image is the bound render target.
        private static IntPtr _ofxrEventFunc = IntPtr.Zero;
        private static CommandBuffer _ofxrCmd;
        private static Camera _ofxrCam;
        private static int _ofxrModeSent = -1;
        private static int _ofxrFlipSent = -1;

        public static bool SptVrPresent;

        // Per-eye (index 0 = mono/left, 1 = right). Flatscreen only ever touches eye 0.
        private static readonly RenderTexture[] _colorRT  = new RenderTexture[2];
        private static readonly RenderTexture[] _depthRT  = new RenderTexture[2];
        private static readonly RenderTexture[] _motionRT = new RenderTexture[2];

        // Cached native texture pointers. GetNativeTexturePtr SYNCHRONIZES the main thread with the
        // render thread under multithreaded rendering (Unity docs) — the stall lasts as long as the
        // render thread is behind
        private static readonly IntPtr[] _colorPtr  = new IntPtr[2];
        private static readonly IntPtr[] _depthPtr  = new IntPtr[2];
        private static readonly IntPtr[] _motionPtr = new IntPtr[2];
        private static IntPtr _opaquePtr;
        private static IntPtr _afterAlphaPtr;
        private static readonly RenderTexture[] _destRT  = new RenderTexture[2];
        private static readonly IntPtr[]        _destPtr = new IntPtr[2];

        // One immutable CommandBuffer per (slot,eye) event id — no Clear + re-record per frame.
        private static readonly CommandBuffer[] _eventCmds = new CommandBuffer[8];
        private static int _lastRenderEyeFrame = -1;

        // Reactive-mask capture: two CommandBuffers bracket the forward-transparent pass, the same way the
        // game's FSR3 wrapper does it — opaque-only color at BeforeForwardAlpha, color right after the
        // transparents at AfterForwardAlpha. The native reactive-mask generator compares the two.
        private static RenderTexture _opaqueRT, _afterAlphaRT;
        private static CommandBuffer _opaqueCmd, _afterAlphaCmd;
        private static Camera _captureCam;
        private static RenderTexture _afterAlphaSrcBound;

        // Depth/motion capture for the immediate path: a CommandBuffer on OUR camera, so the buffers we feed
        // FSR are always the ones our camera rendered (see the comment at the call site).
        private static CommandBuffer _dmCmd;
        private static Camera _dmCam;
        private static RenderTexture _dmDepthBound, _dmMotionBound;
        private static bool _loggedDepthSizeMismatch;

        private static readonly int _camDepthTexId  = Shader.PropertyToID("_CameraDepthTexture");
        private static readonly int _camMotionTexId = Shader.PropertyToID("_CameraMotionVectorsTexture");

        [DllImport(DLL, CallingConvention = CallingConvention.Cdecl)]
        private static extern void Fsr4SetOfxrGuides(int mode);

        [DllImport(DLL, CallingConvention = CallingConvention.Cdecl)]
        private static extern IntPtr Fsr4GetOfxrEventFunc();

        [DllImport(DLL, CallingConvention = CallingConvention.Cdecl)]
        private static extern void Fsr4SetOfxrMotionFlip(int flags);

        static partial void OnNativeLoaded() => _ofxrEventFunc = Fsr4GetOfxrEventFunc();

        // Don't leave the capture blits running once we stop rendering
        static partial void StopCaptures()
        {
            DetachReactiveCapture();
            DetachDepthCapture();
        }

        private static void ForgetFrame()
        {
            StopCaptures();
            _destRT[0] = _destRT[1] = null;        // refetch destination ptr on next use
        }

        public static void IdleTick()
        {
            if (Time.frameCount - _lastRenderEyeFrame > 120)
            {
                if (_captureCam != null) DetachReactiveCapture();
                if (_dmCam != null) DetachDepthCapture();
                if (_fgHudlessCam != null) AttachFgHudless(null);
            }
            if (_initOk)
                SendFgOptions();   // switching frame generation off works in menus too
        }

        // Called from Fsr4RenderPatch in place of the game's FSR3 wrapper.
        // externalCommandBuffer: flatscreen's PostProcessLayer builds its command buffer in OnPreCull
        // (SSAAPropagator.FillCommandBuffer) and runs it later at BeforeImageEffects; VR has no PostProcessLayer
        // and calls from OnRenderImage with null. When a buffer is given, everything that reads this frame's
        // images must be RECORDED into it — doing it immediately feeds FSR the previous frame's color/depth/motion
        // against this frame's jitter, and shows the result a frame late.
        public static bool RenderEye(RenderTexture source, RenderTexture destination, Camera cam,
                                     CommandBuffer externalCommandBuffer, bool opticOrCollimator, RenderTexture afterTransparentRT)
        {
            if (source == null || destination == null || cam == null)
                return false;
            if (_permaFail || !TryInit())
                return false;

            if (!NativeReady(true, out int st))
                return false;

            bool vr = SptVrPresent;
            bool record = externalCommandBuffer != null;
            int eye = ((int)cam.stereoActiveEye) & 1;
            _lastRenderEyeFrame = Time.frameCount;

            // Non-OK status (init warmup, device-lost recovery): Unity may have recreated resources
            // behind our cached native pointers — refetch them this frame. 0 on every normal frame.
            bool ptrRefetch = st != 0;

            bool dbg = Fsr4Config.DebugLog.Value;
            if (dbg) _mainSw.Restart();

            // FSR needs render-res depth + motion, which Unity only produces once the camera has the matching
            // DepthTextureMode.
            cam.depthTextureMode |= DepthTextureMode.Depth | DepthTextureMode.MotionVectors;

            int renderW = source.width;
            int renderH = source.height;
            int outW = destination.width;
            int outH = destination.height;

            // The immediate path's fallback source: the global textures (fetched as Texture objects — name-ref'd
            // blit sources don't resolve in a standalone CB).
            Texture camDepth = null, camMotion = null;
            if (!record)
            {
                camDepth  = Shader.GetGlobalTexture(_camDepthTexId);
                camMotion = Shader.GetGlobalTexture(_camMotionTexId);
                if (camDepth == null || camMotion == null)
                    return false;

                // A global that doesn't match our render size belongs to a different camera — the tell for the
                // optic-camera clobber below. Worth a one-time shout because it silently degrades the upscale.
                if (!_loggedDepthSizeMismatch && (camDepth.width != renderW || camDepth.height != renderH))
                {
                    _loggedDepthSizeMismatch = true;
                    Plugin.MyLog.LogWarning(
                        $"[FSR4] _CameraDepthTexture is {camDepth.width}x{camDepth.height} but our render is " +
                        $"{renderW}x{renderH} — another camera owns the depth/motion globals.");
                }
            }

            // `source` may be a pooled temp RT (ptr changes each frame) — copy into an owned RT so the
            // native shared-texture cache stays valid instead of rebuilding every frame.
            EnsureCopyRT(ref _colorRT[eye],  ref _colorPtr[eye],  renderW, renderH, source.format,             "FSR4Color",  eye);
            EnsureCopyRT(ref _depthRT[eye],  ref _depthPtr[eye],  renderW, renderH, RenderTextureFormat.RFloat, "FSR4Depth",  eye);
            EnsureCopyRT(ref _motionRT[eye], ref _motionPtr[eye], renderW, renderH, RenderTextureFormat.RGHalf, "FSR4Motion", eye);
            if (ptrRefetch)
            {
                _colorPtr[eye]  = _colorRT[eye].GetNativeTexturePtr();
                _depthPtr[eye]  = _depthRT[eye].GetNativeTexturePtr();
                _motionPtr[eye] = _motionRT[eye].GetNativeTexturePtr();
            }

            // destination is the game's persistent output RT — refetch only when its identity changes
            // (a same-object in-place Release+Create would go stale, but no game path does that; any
            // resulting native failure flips status non-OK, which forces a refetch next frame).
            if (!ReferenceEquals(destination, _destRT[eye]) || ptrRefetch)
            {
                _destRT[eye]  = destination;
                _destPtr[eye] = destination.GetNativeTexturePtr();
            }
            IntPtr colorPtr = _colorPtr[eye], outPtr = _destPtr[eye], depthPtr = _depthPtr[eye], motionPtr = _motionPtr[eye];
            if (colorPtr == IntPtr.Zero || outPtr == IntPtr.Zero || depthPtr == IntPtr.Zero || motionPtr == IntPtr.Zero)
                return false;

            // Same-size same-format color goes through the copy engine (no fullscreen draw); depth/motion
            // stay as Blits either way (they convert format to RFloat/RGHalf).
            bool copyColor = source.antiAliasing <= 1 && source.graphicsFormat == _colorRT[eye].graphicsFormat;

            if (record)
            {
                if (copyColor) externalCommandBuffer.CopyTexture(source, _colorRT[eye]);
                else           externalCommandBuffer.Blit(source, _colorRT[eye]);

                // The post-process buffer is a camera-event buffer, so the builtin identifiers resolve to OUR
                // camera's depth/motion — same sources the game's FSR3 binds.
                DetachDepthCapture();
                externalCommandBuffer.Blit(new RenderTargetIdentifier(BuiltinRenderTextureType.ResolvedDepth), _depthRT[eye]);
                externalCommandBuffer.Blit(new RenderTargetIdentifier(BuiltinRenderTextureType.MotionVectors), _motionRT[eye]);
            }
            else
            {
                if (copyColor) UnityEngine.Graphics.CopyTexture(source, _colorRT[eye]);
                else           UnityEngine.Graphics.Blit(source, _colorRT[eye]);

                // The _CameraDepthTexture/_CameraMotionVectorsTexture globals belong to whichever camera rendered
                // last, and aiming an optic puts a SECOND camera in the frame: OpticComponentUpdater copies the
                // main camera's antialiasingMode onto the scope camera's PostProcessLayer, and a TAA-mode layer
                // forces Depth|MotionVectors on its camera — so the scope rebinds both globals from its own square
                // 1024 render at the scope's magnified FOV. Capture through a CommandBuffer on our own camera
                // instead. VR stays on the globals — the CB bakes in one eye's RT and MultiPass renders both eyes
                // through the same camera.
                bool useCameraScoped = !vr;
                bool captured = useCameraScoped && EnsureDepthMotionCapture(cam, eye);
                if (!useCameraScoped)
                    DetachDepthCapture();
                if (!captured)
                {
                    // Globals path, and the bootstrap for the frame the CB above is (re)recorded on — it is
                    // attached before image effects, so it has not run yet when we get here that frame.
                    // VR: SPT-VR's mask cleaner copies instead when the hidden-area mask is on (masked pixels =
                    // far depth + zero motion, so the mask's 1 cm depth and its parallax never reach FSR4).
                    if (!vr || !CopyMaskClean(camDepth, camMotion, _depthRT[eye], _motionRT[eye]))
                    {
                        UnityEngine.Graphics.Blit(camDepth,  _depthRT[eye]);
                        UnityEngine.Graphics.Blit(camMotion, _motionRT[eye]);
                    }
                }
            }

            ReadCamera(cam, out float fovY, out float camNear, out float camFar);

            // SPT-VR zeroes the game's jitter and has its own.
            Vector2 gameJitter = TemporalAntialiasing.jitterPixelSpace;
            Vector2 vrJitter = vr ? GetVrJitter() : Vector2.zero;
            Vector2 jitter = vr && !Fsr4Config.VrUseGameJitter.Value ? vrJitter : gameJitter;
            FedJitter(jitter, out float jitterX, out float jitterY);

            // MV scale: final scale must be {-1,-1} (the game's FSR3 convention); the native ffx-api
            // divides by the MV target size, so pre-multiply by renderSize.
            float mvScaleX = -renderW;
            float mvScaleY = -renderH;

            float dtMs = Time.deltaTime * 1000f;

            // Dynamic resolution is VR-only: it keeps one context alive across the SteamVR dashboard's render-size changes,
            // but it also makes FSR4 pick its generalist DRS model (the native model fix remaps that).
            int flags = ContextFlags(source.format);
            if (vr) flags |= FSR4F_DYNAMIC_RES;

            // Reactive mask (flatscreen + VR). One pair of capture RTs is fine in VR MultiPass: the eyes render
            // sequentially, so each eye's render event copies them before the next eye's pass overwrites them.
            IntPtr opaquePtr = IntPtr.Zero, afterAlphaPtr = IntPtr.Zero;
            if (Fsr4Config.ReactiveMask.Value)
            {
                EnsureReactiveCapture(cam, renderW, renderH, source.format, afterTransparentRT);
                if (ptrRefetch)
                {
                    if (_opaqueRT != null)     _opaquePtr     = _opaqueRT.GetNativeTexturePtr();
                    if (_afterAlphaRT != null) _afterAlphaPtr = _afterAlphaRT.GetNativeTexturePtr();
                }
                opaquePtr = _opaquePtr;
                afterAlphaPtr = _afterAlphaPtr;
                if (opaquePtr != IntPtr.Zero) flags |= FSR4F_REACTIVE;
                if (opticOrCollimator)        flags |= FSR4F_OPTIC;
            }
            else
            {
                DetachReactiveCapture();
            }

            // OFXR-Bridge's frame generation: VR's headset eyes only (the native side does nothing while OFXR isn't loaded)
            int ofxrMode = vr ? (int)Fsr4Config.OfxrGuides.Value : 0;
            if (ofxrMode != _ofxrModeSent)
            {
                Fsr4SetOfxrGuides(ofxrMode);
                _ofxrModeSent = ofxrMode;
            }
            int ofxrFlip = (Fsr4Config.OfxrFlipMotionX.Value ? 1 : 0) | (Fsr4Config.OfxrFlipMotionY.Value ? 2 : 0);
            if (ofxrFlip != _ofxrFlipSent)
            {
                Fsr4SetOfxrMotionFlip(ofxrFlip);
                _ofxrFlipSent = ofxrFlip;
            }
            if (ofxrMode != 0 && cam.stereoEnabled)
                flags |= FSR4F_OFXR_EYE;
            if (cam.stereoEnabled || ofxrMode != (int)EOfxrGuides.HeadsetImage)
                AttachOfxrEvent(ofxrMode == (int)EOfxrGuides.HeadsetImage && cam.stereoEnabled ? cam : null);

            int slot = Time.frameCount & 3;

            if (!vr) flags |= PrepareFrameGeneration(cam, slot, dbg);

            Fsr4SetEyeFrameParams(
                eye, slot,
                colorPtr, depthPtr, motionPtr, outPtr, opaquePtr, afterAlphaPtr,
                renderW, renderH, outW, outH,
                jitterX, jitterY, mvScaleX, mvScaleY,
                camNear, camFar, fovY,
                dtMs, Mathf.Clamp01(Fsr4Config.Sharpness.Value), flags);

            int eventId = (slot << 1) | eye;
            if (record)
            {
                externalCommandBuffer.IssuePluginEvent(_renderEventFunc, eventId);
                externalCommandBuffer.SetRenderTarget(destination);   // leave the buffer targeting the output, like the game's FSR3
            }
            else
            {
                CommandBuffer cmd = _eventCmds[eventId];
                if (cmd == null)
                {
                    cmd = new CommandBuffer { name = "FSR4Bridge" };
                    cmd.IssuePluginEvent(_renderEventFunc, eventId);
                    _eventCmds[eventId] = cmd;
                }
                UnityEngine.Graphics.ExecuteCommandBuffer(cmd);
            }

            if (FollowDebugLog(dbg))
            {
                Plugin.MyLog.LogInfo(
                    $"[FSR4] {(vr ? "VR eye" + eye : "flat")} render {renderW}x{renderH}->{outW}x{outH} " +
                    $"fed=({jitterX:F3},{jitterY:F3}) vrJitter=({vrJitter.x:F3},{vrJitter.y:F3}) " +
                    $"gameJitter=({gameJitter.x:F3},{gameJitter.y:F3}) recorded={record} optic={opticOrCollimator} " +
                    $"afterAlphaSrc={(afterTransparentRT != null ? afterTransparentRT.name : "CameraTarget")}" +
                    (vr ? $" | JITTER-MAG: assumed={GetVrAssumedRenderWidth()}x{GetVrAssumedRenderHeight()} vs actual={renderW}x{renderH}" : ""));
            }

            Report(renderW, renderH, outW, outH, vr ? " (VR)" : "", dbg);
            return true;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static Vector2 GetVrJitter()
        {
            return TarkovVR.Patches.Upscalers.VRJitterComponent.CurrentJitter;
        }

        // An older SPT-VR without the cleaner throws MissingMethodException here: plain copies from then on.
        private static bool _maskCleanMissing;
        private static bool CopyMaskClean(Texture depth, Texture motion, RenderTexture depthDst, RenderTexture motionDst)
        {
            if (_maskCleanMissing) return false;
            try { return CopyMaskCleanTyped(depth, motion, depthDst, motionDst); }
            catch (Exception e) when (e is MissingMethodException || e is TypeLoadException)
            {
                _maskCleanMissing = true;
                Plugin.MyLog.LogInfo("[FSR4] this SPT-VR has no FSR mask cleaner - depth/motion copied as is.");
                return false;
            }
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static bool CopyMaskCleanTyped(Texture depth, Texture motion, RenderTexture depthDst, RenderTexture motionDst)
        {
            return TarkovVR.Source.Graphics.FsrMaskClean.CopyClean(depth, motion, depthDst, motionDst);
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static int GetVrAssumedRenderWidth()
        {
            return TarkovVR.Patches.Upscalers.VRJitterComponent.LastScaledWidth;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static int GetVrAssumedRenderHeight()
        {
            return TarkovVR.Patches.Upscalers.VRJitterComponent.LastScaledHeight;
        }

        // Attach (once) the two reactive-mask captures: opaque-only color at BeforeForwardAlpha, and the color
        // after forward transparents at AfterForwardAlpha. The after-alpha source is the RT the game hands
        // SSAAImpl.SetAfterTransparentRT (WindowsManager's), else the camera target — exactly what the game's
        // FSR3 wrapper compares. Using the final input color instead would count every later image effect as
        // "reactive" and throw away history there.
        private static void EnsureReactiveCapture(Camera cam, int w, int h, RenderTextureFormat fmt, RenderTexture afterSrc)
        {
            bool opaqueRebuilt = NeedsRecreate(_opaqueRT, w, h, fmt);
            bool afterRebuilt  = NeedsRecreate(_afterAlphaRT, w, h, fmt);
            EnsureCopyRT(ref _opaqueRT,     ref _opaquePtr,     w, h, fmt, "FSR4Opaque",     -1);
            EnsureCopyRT(ref _afterAlphaRT, ref _afterAlphaPtr, w, h, fmt, "FSR4AfterAlpha", -1);

            if (_opaqueCmd == null)
                _opaqueCmd = new CommandBuffer { name = "FSR4OpaqueCapture" };
            if (_afterAlphaCmd == null)
                _afterAlphaCmd = new CommandBuffer { name = "FSR4AfterAlphaCapture" };

            if (opaqueRebuilt || _captureCam != cam)
            {
                _opaqueCmd.Clear();
                _opaqueCmd.Blit(new RenderTargetIdentifier(BuiltinRenderTextureType.CameraTarget), _opaqueRT);
            }
            if (afterRebuilt || _captureCam != cam || !ReferenceEquals(afterSrc, _afterAlphaSrcBound))
            {
                _afterAlphaCmd.Clear();
                _afterAlphaCmd.Blit(afterSrc != null ? new RenderTargetIdentifier(afterSrc)
                                                     : new RenderTargetIdentifier(BuiltinRenderTextureType.CameraTarget), _afterAlphaRT);
                _afterAlphaSrcBound = afterSrc;
            }
            if (_captureCam != cam)
            {
                DetachReactiveCapture();
                cam.AddCommandBuffer(CameraEvent.BeforeForwardAlpha, _opaqueCmd);
                cam.AddCommandBuffer(CameraEvent.AfterForwardAlpha, _afterAlphaCmd);
                _captureCam = cam;
            }
        }

        private static void DetachReactiveCapture()
        {
            if (_captureCam != null)
            {
                if (_opaqueCmd != null)     _captureCam.RemoveCommandBuffer(CameraEvent.BeforeForwardAlpha, _opaqueCmd);
                if (_afterAlphaCmd != null) _captureCam.RemoveCommandBuffer(CameraEvent.AfterForwardAlpha, _afterAlphaCmd);
            }
            _captureCam = null;
        }

        // Attach (and keep in sync) a CommandBuffer that blits OUR camera's depth + motion into the owned RTs
        // before image effects. Returns false on the frame it is (re)recorded — the CB's event has already
        // passed by then, so the caller must fill the RTs itself that once.
        private static bool EnsureDepthMotionCapture(Camera cam, int eye)
        {
            if (_dmCmd != null && _dmCam == cam
                && ReferenceEquals(_dmDepthBound, _depthRT[eye]) && ReferenceEquals(_dmMotionBound, _motionRT[eye]))
                return true;

            if (_dmCmd == null)
                _dmCmd = new CommandBuffer { name = "FSR4DepthMotionCapture" };
            _dmCmd.Clear();
            _dmCmd.Blit(new RenderTargetIdentifier(BuiltinRenderTextureType.ResolvedDepth), _depthRT[eye]);
            _dmCmd.Blit(new RenderTargetIdentifier(BuiltinRenderTextureType.MotionVectors), _motionRT[eye]);
            _dmDepthBound  = _depthRT[eye];
            _dmMotionBound = _motionRT[eye];

            if (_dmCam != cam)
            {
                if (_dmCam != null) _dmCam.RemoveCommandBuffer(CameraEvent.BeforeImageEffects, _dmCmd);
                cam.AddCommandBuffer(CameraEvent.BeforeImageEffects, _dmCmd);
                _dmCam = cam;
            }
            return false;
        }

        private static void DetachDepthCapture()
        {
            if (_dmCam != null && _dmCmd != null)
                _dmCam.RemoveCommandBuffer(CameraEvent.BeforeImageEffects, _dmCmd);
            _dmCam = null;
            _dmDepthBound = _dmMotionBound = null;
        }

        // The OFXR guides event at the end of the VR camera (null = none). AfterEverything = after its image effects and the
        // final draw into the headset image, once per eye.
        private static void AttachOfxrEvent(Camera wanted)
        {
            if (wanted == _ofxrCam)
                return;
            if (_ofxrCam != null && _ofxrCmd != null)
                _ofxrCam.RemoveCommandBuffer(CameraEvent.AfterEverything, _ofxrCmd);
            _ofxrCam = null;
            if (wanted == null || _ofxrEventFunc == IntPtr.Zero)
                return;
            if (_ofxrCmd == null)
            {
                _ofxrCmd = new CommandBuffer { name = "FSR4 OFXR guides" };
                _ofxrCmd.IssuePluginEvent(_ofxrEventFunc, 0);
            }
            wanted.AddCommandBuffer(CameraEvent.AfterEverything, _ofxrCmd);
            _ofxrCam = wanted;
        }
    }
}
