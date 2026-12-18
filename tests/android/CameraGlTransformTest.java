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

    private static float[] makeStMatrix(int rotCw, boolean flipH) {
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
        return m;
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

    private static void testDetectStMatrixRotationCw() {
        checkEq(0, CameraGlTransform.detectStMatrixRotationCw(null), "null stMatrix");
        checkEq(0, CameraGlTransform.detectStMatrixRotationCw(new float[4]), "short stMatrix");
        checkEq(0, CameraGlTransform.detectStMatrixRotationCw(makeStMatrix(0, false)), "stMatrix 0");
        checkEq(90, CameraGlTransform.detectStMatrixRotationCw(makeStMatrix(90, false)), "stMatrix 90");
        checkEq(180, CameraGlTransform.detectStMatrixRotationCw(makeStMatrix(180, false)), "stMatrix 180");
        checkEq(270, CameraGlTransform.detectStMatrixRotationCw(makeStMatrix(270, false)), "stMatrix 270");
        checkEq(90, CameraGlTransform.detectStMatrixRotationCw(makeStMatrix(90, true)), "stMatrix 90+flipH");
    }

    private static void testAspectAndRotationCompensation() {
        // V2419A back camera: raw 1920x1440, sensorOrientation=90 (desiredRawRot=0), stMatrix bakes 90 CW.
        float[] st90 = makeStMatrix(90, false);
        checkEq(270, CameraGlTransform.computeShaderRotation(0, st90), "V2419A shaderRot");
        float[] aspectV2419A = CameraGlTransform.computeOesAspectScale(1920, 1440, 1280, 960, 0, st90);
        checkNear(1.0f, aspectV2419A[0], "V2419A aspect X");
        checkNear(1.0f, aspectV2419A[1], "V2419A aspect Y");

        // Unrotated 4:3 back camera: raw 1920x1440, desiredRawRot=0, stMatrix 0 CW.
        float[] st0 = makeStMatrix(0, false);
        checkEq(0, CameraGlTransform.computeShaderRotation(0, st0), "unrotated shaderRot");
        float[] aspect43 = CameraGlTransform.computeOesAspectScale(1920, 1440, 1280, 960, 0, st0);
        checkNear(1.0f, aspect43[0], "unrotated 4:3 aspect X");
        checkNear(1.0f, aspect43[1], "unrotated 4:3 aspect Y");

        // 16:9 stream (1920x1080) center-cropped into 4:3 (1280x960): crop X to 0.75.
        float[] aspect169 = CameraGlTransform.computeOesAspectScale(1920, 1080, 1280, 960, 0, st0);
        checkNear(0.75f, aspect169[0], "16:9->4:3 crop X");
        checkNear(1.0f, aspect169[1], "16:9->4:3 crop Y");

        // Front camera: sensorOrientation=270 (desiredRawRot=180) with stMatrix=0 and stMatrix=270.
        checkEq(180, CameraGlTransform.computeShaderRotation(180, st0), "front st0 shaderRot");
        checkEq(270, CameraGlTransform.computeShaderRotation(180, makeStMatrix(270, false)), "front st270 shaderRot");
        float[] aspectFront = CameraGlTransform.computeOesAspectScale(
                1920, 1440, 1280, 960, 180, makeStMatrix(270, false));
        checkNear(1.0f, aspectFront[0], "front st270 aspect X");
        checkNear(1.0f, aspectFront[1], "front st270 aspect Y");

        // Invalid dimensions fall back safely to 1:1.
        float[] invalid = CameraGlTransform.computeOesAspectScale(0, 1080, 1280, 960, 0, st0);
        checkNear(1.0f, invalid[0], "invalid aspect X");
        checkNear(1.0f, invalid[1], "invalid aspect Y");
    }

    public static void main(String[] args) {
        testNormalizeRotation();
        testDetectStMatrixRotationCw();
        testAspectAndRotationCompensation();
        if (failures != 0) {
            System.err.println(failures + " CameraGlTransformTest failure(s)");
            System.exit(1);
        }
        System.out.println("CameraGlTransformTest: ok");
    }
}
