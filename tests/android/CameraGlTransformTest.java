// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

public final class CameraGlTransformTest {
    private static int failures;

    private static void checkEq(int expected, int actual, String label) {
        if (expected != actual) {
            System.err.println("FAIL: " + label + ": expected " + expected + ", got " + actual);
            failures++;
        }
    }

    private static void checkNear(float expected, float actual, String label) {
        if (Math.abs(expected - actual) > 1e-4f) {
            System.err.println("FAIL: " + label + ": expected " + expected + ", got " + actual);
            failures++;
        }
    }

    private static float[] makeStMatrix(int rotCw, boolean flipH, boolean flipV) {
        float[] m = new float[16];
        switch (rotCw) {
            case 90:
                m[1] = -1f;
                m[4] = -1f;
                break;
            case 180:
                m[0] = -1f;
                m[5] = 1f;
                break;
            case 270:
                m[1] = 1f;
                m[4] = 1f;
                break;
            default:
                m[0] = 1f;
                m[5] = -1f;
                break;
        }
        if (flipH) {
            m[0] = -m[0];
            m[1] = -m[1];
        }
        if (flipV) {
            m[4] = -m[4];
            m[5] = -m[5];
        }
        // Real SurfaceTexture transforms keep [0, 1]^2 mapped onto [0, 1]^2 around (0.5, 0.5).
        m[12] = 0.5f - 0.5f * (m[0] + m[4]);
        m[13] = 0.5f - 0.5f * (m[1] + m[5]);
        return m;
    }

    private static void applySampleTransform(
            float px, float py, float[] sampleMat, float[] stMatrix, float[] outSt) {
        float uvx = sampleMat[0] * px + sampleMat[2] * py + 0.5f;
        float uvy = sampleMat[1] * px + sampleMat[3] * py + 0.5f;
        float vx = uvx;
        float vy = 1.0f - uvy;
        outSt[0] = stMatrix[0] * vx + stMatrix[4] * vy + stMatrix[12];
        outSt[1] = stMatrix[1] * vx + stMatrix[5] * vy + stMatrix[13];
    }

    private static void expectedRawStForRotation(
            float px, float py, int desiredRotDeg, float[] outRaw) {
        float[] idSt = makeStMatrix(0, false, false);
        float[] targetMat;
        switch (CameraGlTransform.normalizeRotation(desiredRotDeg)) {
            case 90:
                targetMat = new float[]{0f, -1f, 1f, 0f};
                break;
            case 180:
                targetMat = new float[]{-1f, 0f, 0f, -1f};
                break;
            case 270:
                targetMat = new float[]{0f, 1f, -1f, 0f};
                break;
            default:
                targetMat = new float[]{1f, 0f, 0f, 1f};
                break;
        }
        applySampleTransform(px, py, targetMat, idSt, outRaw);
    }

    private static void testNormalizeRotation() {
        checkEq(0, CameraGlTransform.normalizeRotation(0), "rot 0");
        checkEq(90, CameraGlTransform.normalizeRotation(90), "rot 90");
        checkEq(180, CameraGlTransform.normalizeRotation(180), "rot 180");
        checkEq(270, CameraGlTransform.normalizeRotation(270), "rot 270");
        checkEq(0, CameraGlTransform.normalizeRotation(360), "rot 360");
        checkEq(270, CameraGlTransform.normalizeRotation(-90), "rot -90");
        checkEq(0, CameraGlTransform.normalizeRotation(45), "rot non-cardinal");
    }

    private static void testDetectStMatrixRotationAndMirror() {
        checkEq(0, CameraGlTransform.detectStMatrixRotationCw(null), "null stMatrix");
        checkEq(0, CameraGlTransform.detectStMatrixRotationCw(new float[4]), "short stMatrix");
        checkEq(0, CameraGlTransform.detectStMatrixRotationCw(makeStMatrix(0, false, false)), "stMatrix 0");
        checkEq(90, CameraGlTransform.detectStMatrixRotationCw(makeStMatrix(90, false, false)), "stMatrix 90");
        checkEq(180, CameraGlTransform.detectStMatrixRotationCw(makeStMatrix(180, false, false)), "stMatrix 180");
        checkEq(270, CameraGlTransform.detectStMatrixRotationCw(makeStMatrix(270, false, false)), "stMatrix 270");
        checkEq(90, CameraGlTransform.detectStMatrixRotationCw(makeStMatrix(90, true, false)), "stMatrix 90+flipH");

        checkEq(0, CameraGlTransform.detectStMatrixMirrored(null) ? 1 : 0, "null mirrored");
        checkEq(0, CameraGlTransform.detectStMatrixMirrored(makeStMatrix(90, false, false)) ? 1 : 0, "unmirrored 90");
        checkEq(1, CameraGlTransform.detectStMatrixMirrored(makeStMatrix(90, true, false)) ? 1 : 0, "mirrored 90 flipH");
        checkEq(1, CameraGlTransform.detectStMatrixMirrored(makeStMatrix(0, false, true)) ? 1 : 0, "mirrored 0 flipV");
        checkEq(0, CameraGlTransform.detectStMatrixMirrored(makeStMatrix(180, true, true)) ? 1 : 0, "double flip unmirrored");
    }

    private static void testAsymmetricDihedralCompensation() {
        int[] rots = {0, 90, 180, 270};
        boolean[][] flips = {{false, false}, {true, false}, {false, true}};
        float px = 0.3f;
        float py = -0.2f;
        float[] actualSt = new float[2];
        float[] expectedSt = new float[2];

        for (int stRot : rots) {
            for (boolean[] flip : flips) {
                float[] stMatrix = makeStMatrix(stRot, flip[0], flip[1]);
                for (int desiredRot : rots) {
                    float[] sampleMat = CameraGlTransform.computeOesSampleMatrix(desiredRot, stMatrix);
                    applySampleTransform(px, py, sampleMat, stMatrix, actualSt);
                    expectedRawStForRotation(px, py, desiredRot, expectedSt);
                    String label = "st=" + stRot + " flipH=" + flip[0] + " flipV=" + flip[1]
                            + " desired=" + desiredRot;
                    checkNear(expectedSt[0], actualSt[0], label + " st.x");
                    checkNear(expectedSt[1], actualSt[1], label + " st.y");
                }
            }
        }
    }

    private static void testAspectAndRotationCompensation() {
        // V2419A back camera: raw 1920x1440, sensorOrientation=90 (desiredRawRot=0), stMatrix bakes 90 CW.
        float[] st90 = makeStMatrix(90, false, false);
        checkEq(270, CameraGlTransform.computeShaderRotation(0, st90), "V2419A shaderRot");
        float[] aspectV2419A = CameraGlTransform.computeOesAspectScale(1920, 1440, 1280, 960, 0, st90);
        checkNear(1.0f, aspectV2419A[0], "V2419A aspect X");
        checkNear(1.0f, aspectV2419A[1], "V2419A aspect Y");

        // Unrotated 4:3 back camera: raw 1920x1440, desiredRawRot=0, stMatrix 0 CW.
        float[] st0 = makeStMatrix(0, false, false);
        checkEq(0, CameraGlTransform.computeShaderRotation(0, st0), "unrotated shaderRot");
        float[] aspect43 = CameraGlTransform.computeOesAspectScale(1920, 1440, 1280, 960, 0, st0);
        checkNear(1.0f, aspect43[0], "unrotated 4:3 aspect X");
        checkNear(1.0f, aspect43[1], "unrotated 4:3 aspect Y");

        // 16:9 stream (1920x1080) center-cropped into 4:3 (1280x960): crop X to 0.75.
        float[] aspect169 = CameraGlTransform.computeOesAspectScale(1920, 1080, 1280, 960, 0, st0);
        checkNear(0.75f, aspect169[0], "16:9->4:3 crop X");
        checkNear(1.0f, aspect169[1], "16:9->4:3 crop Y");

        // Front camera: sensorOrientation=270 (desiredRawRot=180) with stMatrix=0 and mirrored stMatrix=270.
        checkEq(180, CameraGlTransform.computeShaderRotation(180, st0), "front st0 shaderRot");
        checkEq(270, CameraGlTransform.computeShaderRotation(180, makeStMatrix(270, false, false)), "front st270 shaderRot");
        float[] aspectFront = CameraGlTransform.computeOesAspectScale(
                1920, 1440, 1280, 960, 180, makeStMatrix(270, true, false));
        checkNear(1.0f, aspectFront[0], "front st270 aspect X");
        checkNear(1.0f, aspectFront[1], "front st270 aspect Y");

        // Invalid dimensions fall back safely to 1:1.
        float[] invalid = CameraGlTransform.computeOesAspectScale(0, 1080, 1280, 960, 0, st0);
        checkNear(1.0f, invalid[0], "invalid aspect X");
        checkNear(1.0f, invalid[1], "invalid aspect Y");
    }

    private static void testBt601VideoRange420v() {
        checkEq(16, CameraGlTransform.rgbToVideoY(0f, 0f, 0f), "black Y");
        checkEq(128, CameraGlTransform.rgbToVideoU(0f, 0f, 0f), "black U");
        checkEq(128, CameraGlTransform.rgbToVideoV(0f, 0f, 0f), "black V");

        checkEq(235, CameraGlTransform.rgbToVideoY(1f, 1f, 1f), "white Y");
        checkEq(128, CameraGlTransform.rgbToVideoU(1f, 1f, 1f), "white U");
        checkEq(128, CameraGlTransform.rgbToVideoV(1f, 1f, 1f), "white V");

        checkEq(81, CameraGlTransform.rgbToVideoY(1f, 0f, 0f), "red Y");
        checkEq(90, CameraGlTransform.rgbToVideoU(1f, 0f, 0f), "red U");
        checkEq(240, CameraGlTransform.rgbToVideoV(1f, 0f, 0f), "red V");

        checkEq(145, CameraGlTransform.rgbToVideoY(0f, 1f, 0f), "green Y");
        checkEq(54, CameraGlTransform.rgbToVideoU(0f, 1f, 0f), "green U");
        checkEq(34, CameraGlTransform.rgbToVideoV(0f, 1f, 0f), "green V");

        checkEq(41, CameraGlTransform.rgbToVideoY(0f, 0f, 1f), "blue Y");
        checkEq(240, CameraGlTransform.rgbToVideoU(0f, 0f, 1f), "blue U");
        checkEq(110, CameraGlTransform.rgbToVideoV(0f, 0f, 1f), "blue V");
    }

    public static void main(String[] args) {
        testNormalizeRotation();
        testDetectStMatrixRotationAndMirror();
        testAsymmetricDihedralCompensation();
        testAspectAndRotationCompensation();
        testBt601VideoRange420v();
        if (failures != 0) {
            System.err.println(failures + " CameraGlTransformTest failure(s)");
            System.exit(1);
        }
        System.out.println("CameraGlTransformTest: ok");
    }
}
