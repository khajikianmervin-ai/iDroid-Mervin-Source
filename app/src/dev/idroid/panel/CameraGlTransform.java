// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/**
 * Pure-Java rotation and aspect-ratio math for the SurfaceTexture OES-to-NV12 pipeline.
 */
final class CameraGlTransform {
    static final int UNIFIED_WIDTH = 1280;
    static final int UNIFIED_HEIGHT = 960;

    private CameraGlTransform() { }

    static int normalizeRotation(int degrees) {
        int r = ((degrees % 360) + 360) % 360;
        if (r == 90 || r == 180 || r == 270) return r;
        return 0;
    }

    /**
     * Detects the clockwise rotation already baked into a SurfaceTexture 4x4 column-major transform
     * matrix {@code m} after accounting for the standard top-down GL flip ({@code uv.y -> 1 - uv.y}).
     */
    static int detectStMatrixRotationCw(float[] m) {
        if (m == null || m.length < 16) return 0;
        if (Math.abs(m[1]) > Math.abs(m[0])) {
            return (-m[4] >= 0f) ? 90 : 270;
        }
        return (-m[5] >= 0f) ? 0 : 180;
    }

    static int computeShaderRotation(int desiredRawRotDeg, float[] stMatrix) {
        return normalizeRotation(desiredRawRotDeg - detectStMatrixRotationCw(stMatrix));
    }

    /**
     * Computes center-crop UV scale factors {@code (scaleX, scaleY)} applied in output normalized
     * space before inverse {@code shaderRot} so the raw stream {@code (rawSrcW x rawSrcH)} maps
     * onto {@code (outW x outH)} without aspect-ratio distortion.
     */
    static float[] computeOesAspectScale(
            int rawSrcW, int rawSrcH, int outW, int outH, int desiredRawRotDeg, float[] stMatrix) {
        if (rawSrcW <= 0 || rawSrcH <= 0 || outW <= 0 || outH <= 0) {
            return new float[]{1f, 1f};
        }
        int stRot = detectStMatrixRotationCw(stMatrix);
        int shaderRot = normalizeRotation(desiredRawRotDeg - stRot);
        int stW = (stRot == 90 || stRot == 270) ? rawSrcH : rawSrcW;
        int stH = (stRot == 90 || stRot == 270) ? rawSrcW : rawSrcH;
        float effW = (shaderRot == 90 || shaderRot == 270) ? stH : stW;
        float effH = (shaderRot == 90 || shaderRot == 270) ? stW : stH;
        float srcAspect = effW / effH;
        float outAspect = (float) outW / (float) outH;
        if (Math.abs(srcAspect - outAspect) < 1e-4f) {
            return new float[]{1f, 1f};
        }
        if (srcAspect > outAspect) {
            return new float[]{outAspect / srcAspect, 1f};
        }
        return new float[]{1f, srcAspect / outAspect};
    }
}
