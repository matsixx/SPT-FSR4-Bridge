// FSR4 Bridge - AMD FSR4 for Single Player Tarkov
// Copyright (C) 2026 matsix
//
// This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public
// License version 3 as published by the Free Software Foundation. It is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
// See LICENSE.txt for the full license, or <https://www.gnu.org/licenses/>.

using RenderStackStructure.FSR3;
using System;
using System.Collections.Generic;
using UnityEngine;
using UnityEngine.Rendering;

namespace FSR4Bridge.Source
{
    // 5.0: the frame as the game's FSR3Wrapper.PrepareOutput gives it, flatscreen and each of SPT-VR's eyes.
    internal static partial class Fsr4Bridge
    {
        // What one upscaled picture keeps from frame to frame
        private sealed class Picture
        {
            // Copies of this frame's depth and motion: only Unity's built-in identifiers reach them, and those have no pointer.
            public RenderTexture DepthRT, MotionRT;

            // The picture before and after the forward transparents, taken in the game's own two capture buffers. The native
            // reactive-mask generator compares the two.
            public RenderTexture OpaqueRT, AfterAlphaRT;

            // Cached native texture pointers: GetNativeTexturePtr makes the main thread wait for the render thread.
            public IntPtr ColorPtr, DepthPtr, MotionPtr, OpaquePtr, AfterAlphaPtr, DestPtr;
            public int ColorId, DestId;   // instance ids: the game makes new textures when a size changes

            public int LastRenderFrame = -1;
            public int LastCameraId;
        }

        // The native side keeps two histories: 0 is the game's camera or the headset's left eye, 1 the headset's right eye.
        private static readonly Picture[] _pictures = { new Picture(), new Picture() };

        // SPT-VR's cameras, by instance id: 0 left, 1 right, -1 not a headset's
        private static readonly Dictionary<int, int> _headsetEyes = new Dictionary<int, int>();
        private static int _lastHeadsetFrame = -1000;

        private static void ForgetFrame()
        {
            foreach (Picture picture in _pictures)
                picture.ColorId = picture.DestId = 0;   // fetch the pointers again on next use
        }

        public static void IdleTick()
        {
            if (_fgHudlessCam != null && Time.frameCount - _pictures[0].LastRenderFrame > 120)
                AttachFgHudless(null);
            if (_initOk)
                SendFgOptions();   // switching frame generation off works in menus too
        }

        // SPT-VR draws the world with one camera per eye and names them for it
        public static int HeadsetEye(Camera cam)
        {
            int id = cam.GetInstanceID();
            if (!_headsetEyes.TryGetValue(id, out int eye))
            {
                string name = cam.name;
                eye = name.StartsWith("VR Eye Left", StringComparison.Ordinal) ? 0 : name.StartsWith("VR Eye Right", StringComparison.Ordinal) ? 1 : -1;
                _headsetEyes[id] = eye;
            }
            return eye;
        }

        // Called from Fsr4RenderPatch in place of the game's FSR3. The game records its whole frame before the camera draws,
        // so nothing here may read a picture right away: everything goes into the buffers it hands over.
        // jitter = this frame's, in pixels; buffer = the upscaler's, run before image effects.
        public static bool Render(FSR3Wrapper wrapper, RenderTexture source, RenderTexture destination, Vector2 jitter,
                                  Camera cam, bool opticOrCollimator, CommandBuffer buffer)
        {
            if (source == null || destination == null || cam == null || buffer == null)
                return false;
            if (_permaFail || !TryInit())
                return false;

            // One history for each eye, or for the game's camera: any other camera with FSR3 keeps the game's.
            int cameraId = cam.GetInstanceID();
            int headsetEye = HeadsetEye(cam);
            if (headsetEye >= 0)
                _lastHeadsetFrame = Time.frameCount;
            else if (Time.frameCount - _lastHeadsetFrame <= 1)
                return false;
            int eye = Math.Max(headsetEye, 0);
            Picture picture = _pictures[eye];
            if (picture.LastRenderFrame == Time.frameCount && cameraId != picture.LastCameraId)
                return false;

            if (!NativeReady(eye == 0, out int st))
                return false;

            picture.LastRenderFrame = Time.frameCount;
            picture.LastCameraId = cameraId;

            // Non-OK status (init warmup, device-lost recovery): Unity may have recreated resources
            // behind our cached native pointers — refetch them this frame. 0 on every normal frame.
            bool ptrRefetch = st != 0;

            bool dbg = Fsr4Config.DebugLog.Value;
            if (dbg) _mainSw.Restart();

            int renderW = source.width;
            int renderH = source.height;
            int outW = destination.width;
            int outH = destination.height;
            RenderTextureFormat sourceFormat = source.format;

            EnsureCopyRT(ref picture.DepthRT,  ref picture.DepthPtr,  renderW, renderH, RenderTextureFormat.RFloat, "FSR4Depth",  eye, ptrRefetch);
            EnsureCopyRT(ref picture.MotionRT, ref picture.MotionPtr, renderW, renderH, RenderTextureFormat.RGHalf, "FSR4Motion", eye, ptrRefetch);

            RefreshPointer(source, ref picture.ColorId, ref picture.ColorPtr, ptrRefetch);
            RefreshPointer(destination, ref picture.DestId, ref picture.DestPtr, ptrRefetch);
            if (picture.ColorPtr == IntPtr.Zero || picture.DestPtr == IntPtr.Zero || picture.DepthPtr == IntPtr.Zero || picture.MotionPtr == IntPtr.Zero)
                return false;

            // The upscaler has already copied the camera's picture into source, in this same buffer. It is a camera-event
            // buffer, so the builtin identifiers are OUR camera's depth/motion — the same sources the game's FSR3 binds.
            buffer.Blit(new RenderTargetIdentifier(BuiltinRenderTextureType.ResolvedDepth), new RenderTargetIdentifier(picture.DepthRT));
            buffer.Blit(new RenderTargetIdentifier(BuiltinRenderTextureType.MotionVectors), new RenderTargetIdentifier(picture.MotionRT));

            ReadCamera(cam, out float fovY, out float camNear, out float camFar);
            FedJitter(jitter, out float jitterX, out float jitterY);

            // MV scale: final scale must be {-1,-1} (the game's FSR3 convention); the native ffx-api
            // divides by the MV target size, so pre-multiply by renderSize.
            float mvScaleX = -renderW;
            float mvScaleY = -renderH;

            float dtMs = Time.deltaTime * 1000f;

            int flags = ContextFlags(sourceFormat);

            // Reactive mask
            IntPtr opaquePtr = IntPtr.Zero, afterAlphaPtr = IntPtr.Zero;
            if (Fsr4Config.ReactiveMask.Value)
            {
                RecordReactiveCapture(wrapper, picture, eye, renderW, renderH, sourceFormat, ptrRefetch);
                opaquePtr = picture.OpaquePtr;
                afterAlphaPtr = picture.AfterAlphaPtr;
                if (opaquePtr != IntPtr.Zero) flags |= FSR4F_REACTIVE;
                if (opticOrCollimator)        flags |= FSR4F_OPTIC;
            }
            else
            {
                wrapper._cmdBufBeforeAlpha.Clear();
                wrapper._cmdBufAfterAlpha.Clear();
            }

            int slot = Time.frameCount & 3;

            // For the monitor, never for a headset's eye
            if (headsetEye < 0) flags |= PrepareFrameGeneration(cam, slot, dbg);

            Fsr4SetEyeFrameParams(
                eye, slot,
                picture.ColorPtr, picture.DepthPtr, picture.MotionPtr, picture.DestPtr, opaquePtr, afterAlphaPtr,
                renderW, renderH, outW, outH,
                jitterX, jitterY, mvScaleX, mvScaleY,
                camNear, camFar, fovY,
                dtMs, Math.Clamp(Fsr4Config.Sharpness.Value, 0f, 1f), flags);

            buffer.IssuePluginEvent(_renderEventFunc, (slot << 1) | eye);
            buffer.SetRenderTarget(new RenderTargetIdentifier(destination));   // leave the buffer targeting the output, like the game's FSR3

            if (FollowDebugLog(dbg))
            {
                Plugin.MyLog.LogInfo(
                    $"[FSR4] eye {eye} render {renderW}x{renderH}->{outW}x{outH} fed=({jitterX:F3},{jitterY:F3}) " +
                    $"gameJitter=({jitter.x:F3},{jitter.y:F3}) optic={opticOrCollimator} source={sourceFormat} fov={fovY * 57.29578f:F1}");
            }

            Report(renderW, renderH, outW, outH, "", dbg);
            return true;
        }

        // The game's FSR3 upscaler owns two buffers that run right before and right after the forward transparents. While
        // FSR4 draws they fill our textures, from the source the game's FSR3 reads (the camera's target).
        private static void RecordReactiveCapture(FSR3Wrapper wrapper, Picture picture, int eye, int w, int h, RenderTextureFormat fmt, bool ptrRefetch)
        {
            EnsureCopyRT(ref picture.OpaqueRT,     ref picture.OpaquePtr,     w, h, fmt, "FSR4Opaque",     eye, ptrRefetch);
            EnsureCopyRT(ref picture.AfterAlphaRT, ref picture.AfterAlphaPtr, w, h, fmt, "FSR4AfterAlpha", eye, ptrRefetch);

            var cameraTarget = new RenderTargetIdentifier(BuiltinRenderTextureType.CameraTarget);
            CommandBuffer before = wrapper._cmdBufBeforeAlpha, after = wrapper._cmdBufAfterAlpha;
            before.Clear();
            before.Blit(cameraTarget, new RenderTargetIdentifier(picture.OpaqueRT));
            after.Clear();
            after.Blit(cameraTarget, new RenderTargetIdentifier(picture.AfterAlphaRT));
        }

        private static void RefreshPointer(RenderTexture texture, ref int id, ref IntPtr ptr, bool ptrRefetch)
        {
            int now = texture.GetInstanceID();
            if (now == id && !ptrRefetch)
                return;
            id = now;
            ptr = texture.GetNativeTexturePtr();
        }
    }
}
