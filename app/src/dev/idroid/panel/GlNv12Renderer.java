// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.opengl.EGL14;
import android.opengl.EGLConfig;
import android.opengl.EGLContext;
import android.opengl.EGLDisplay;
import android.opengl.EGLSurface;
import android.opengl.GLES11Ext;
import android.opengl.GLES20;
import android.opengl.GLES30;
import android.util.Log;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.FloatBuffer;

/**
 * Offscreen EGL/OpenGL ES renderer that transforms an external OES {@code SurfaceTexture}
 * (rotation and 4:3 aspect center-crop) and packs tightly-aligned BT.601 NV12 directly into an
 * RGBA8 FBO, using dual GLES3 PBOs for low-latency async readback with GLES2 synchronous fallback.
 *
 * <p>All methods must be called on the same dedicated GL thread.</p>
 */
final class GlNv12Renderer {
    private static final String TAG = "iDroidCamera";

    private static final String VERT_SHADER =
            "attribute vec2 aPos;\n"
            + "void main() {\n"
            + "  gl_Position = vec4(aPos, 0.0, 1.0);\n"
            + "}\n";

    private static final String FRAG_SHADER_OES =
            "#extension GL_OES_EGL_image_external : require\n"
            + "precision highp float;\n"
            + "uniform samplerExternalOES uTex;\n"
            + "uniform mat4 uStMatrix;\n"
            + "uniform vec2 uOutSize;\n"
            + "uniform vec2 uAspectScale;\n"
            + "uniform mat2 uSampleMat;\n"
            + "vec3 fetchRaw(vec2 uv) {\n"
            + "  vec4 st = uStMatrix * vec4(uv.x, 1.0 - uv.y, 0.0, 1.0);\n"
            + "  return texture2D(uTex, st.xy).rgb;\n"
            + "}\n"
            + "vec3 sampleAt(float px, float py) {\n"
            + "  vec2 p = vec2((px + 0.5) / uOutSize.x - 0.5, (py + 0.5) / uOutSize.y - 0.5);\n"
            + "  p *= uAspectScale;\n"
            + "  vec2 uv = uSampleMat * p + 0.5;\n"
            + "  if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0) return vec3(0.0);\n"
            + "  return fetchRaw(uv);\n"
            + "}\n"
            + "float rgbToY(vec3 c) {\n"
            + "  float y = dot(c, vec3(0.299, 0.587, 0.114)) * (219.0 / 255.0) + (16.0 / 255.0);\n"
            + "  return clamp(y, 16.0 / 255.0, 235.0 / 255.0);\n"
            + "}\n"
            + "vec2 rgbToUv(vec3 c) {\n"
            + "  float u = dot(c, vec3(-0.168736, -0.331264, 0.5)) * (224.0 / 255.0) + (128.0 / 255.0);\n"
            + "  float v = dot(c, vec3(0.5, -0.418688, -0.081312)) * (224.0 / 255.0) + (128.0 / 255.0);\n"
            + "  return clamp(vec2(u, v), 16.0 / 255.0, 240.0 / 255.0);\n"
            + "}\n"
            + "void main() {\n"
            + "  float gx = floor(gl_FragCoord.x);\n"
            + "  float gy = floor(gl_FragCoord.y);\n"
            + "  float baseX = gx * 4.0;\n"
            + "  if (gy < uOutSize.y) {\n"
            + "    float y0 = rgbToY(sampleAt(baseX, gy));\n"
            + "    float y1 = rgbToY(sampleAt(baseX + 1.0, gy));\n"
            + "    float y2 = rgbToY(sampleAt(baseX + 2.0, gy));\n"
            + "    float y3 = rgbToY(sampleAt(baseX + 3.0, gy));\n"
            + "    gl_FragColor = vec4(y0, y1, y2, y3);\n"
            + "  } else {\n"
            + "    float uvRow = gy - uOutSize.y;\n"
            + "    float py = uvRow * 2.0 + 0.5;\n"
            + "    vec2 uv0 = rgbToUv(sampleAt(baseX + 0.5, py));\n"
            + "    vec2 uv1 = rgbToUv(sampleAt(baseX + 2.5, py));\n"
            + "    gl_FragColor = vec4(uv0.x, uv0.y, uv1.x, uv1.y);\n"
            + "  }\n"
            + "}\n";

    private static final float[] QUAD_COORDS = {
            -1f, -1f,
             1f, -1f,
            -1f,  1f,
             1f,  1f,
    };

    private final int outW;
    private final int outH;
    private final int fboW;
    private final int fboH;
    private final int nv12Bytes;

    private EGLDisplay display = EGL14.EGL_NO_DISPLAY;
    private EGLContext context = EGL14.EGL_NO_CONTEXT;
    private EGLSurface surface = EGL14.EGL_NO_SURFACE;
    private boolean eglInitialized;
    private boolean isEs3;

    private int fboId;
    private int fboTexId;
    private final int[] pbos = new int[2];
    private final long[] pboTimestamps = new long[2];
    private int pboIndex;
    private boolean pboPrimed;
    private long lastReadTimestampNs;
    private ByteBuffer syncReadBuf;

    private final FloatBuffer quadBuf;

    private int oesProgram;
    private int oesPosLoc;
    private int oesTexLoc;
    private int oesStMatrixLoc;
    private int oesOutSizeLoc;
    private int oesAspectLoc;
    private int oesSampleMatLoc;

    private boolean released;

    GlNv12Renderer(int outW, int outH) {
        if ((outW & 3) != 0 || (outH & 1) != 0 || outW <= 0 || outH <= 0) {
            throw new IllegalArgumentException("NV12 output must have W%4==0 and H%2==0");
        }
        this.outW = outW;
        this.outH = outH;
        this.fboW = outW / 4;
        this.fboH = outH * 3 / 2;
        this.nv12Bytes = outW * outH * 3 / 2;

        quadBuf = ByteBuffer.allocateDirect(QUAD_COORDS.length * 4)
                .order(ByteOrder.nativeOrder())
                .asFloatBuffer();
        quadBuf.put(QUAD_COORDS).position(0);

        try {
            initEgl();
            initGl();
        } catch (RuntimeException e) {
            release();
            throw e;
        }
    }

    private void initEgl() {
        display = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY);
        if (display == EGL14.EGL_NO_DISPLAY) {
            throw new RuntimeException("eglGetDisplay failed");
        }
        int[] ver = new int[2];
        if (!EGL14.eglInitialize(display, ver, 0, ver, 1)) {
            display = EGL14.EGL_NO_DISPLAY;
            throw new RuntimeException("eglInitialize failed");
        }
        eglInitialized = true;
        int[] es3Attribs = {
                EGL14.EGL_RED_SIZE, 8,
                EGL14.EGL_GREEN_SIZE, 8,
                EGL14.EGL_BLUE_SIZE, 8,
                EGL14.EGL_ALPHA_SIZE, 8,
                EGL14.EGL_RENDERABLE_TYPE, 0x0040, // EGL_OPENGL_ES3_BIT_KHR
                EGL14.EGL_SURFACE_TYPE, EGL14.EGL_PBUFFER_BIT,
                EGL14.EGL_NONE
        };
        EGLConfig[] configs = new EGLConfig[1];
        int[] numConfigs = new int[1];
        boolean wantEs3 = EGL14.eglChooseConfig(display, es3Attribs, 0, configs, 0, 1, numConfigs, 0)
                && numConfigs[0] > 0;
        if (wantEs3) {
            int[] ctx3 = {EGL14.EGL_CONTEXT_CLIENT_VERSION, 3, EGL14.EGL_NONE};
            context = EGL14.eglCreateContext(display, configs[0], EGL14.EGL_NO_CONTEXT, ctx3, 0);
            if (context != EGL14.EGL_NO_CONTEXT) {
                isEs3 = true;
            }
        }
        if (context == EGL14.EGL_NO_CONTEXT) {
            int[] es2Attribs = {
                    EGL14.EGL_RED_SIZE, 8,
                    EGL14.EGL_GREEN_SIZE, 8,
                    EGL14.EGL_BLUE_SIZE, 8,
                    EGL14.EGL_ALPHA_SIZE, 8,
                    EGL14.EGL_RENDERABLE_TYPE, EGL14.EGL_OPENGL_ES2_BIT,
                    EGL14.EGL_SURFACE_TYPE, EGL14.EGL_PBUFFER_BIT,
                    EGL14.EGL_NONE
            };
            if (!EGL14.eglChooseConfig(display, es2Attribs, 0, configs, 0, 1, numConfigs, 0)
                    || numConfigs[0] <= 0) {
                throw new RuntimeException("eglChooseConfig failed");
            }
            int[] ctx2 = {EGL14.EGL_CONTEXT_CLIENT_VERSION, 2, EGL14.EGL_NONE};
            context = EGL14.eglCreateContext(display, configs[0], EGL14.EGL_NO_CONTEXT, ctx2, 0);
            if (context == EGL14.EGL_NO_CONTEXT) {
                throw new RuntimeException("eglCreateContext failed");
            }
            isEs3 = false;
        }
        int[] pbufAttribs = {EGL14.EGL_WIDTH, 1, EGL14.EGL_HEIGHT, 1, EGL14.EGL_NONE};
        surface = EGL14.eglCreatePbufferSurface(display, configs[0], pbufAttribs, 0);
        if (surface == EGL14.EGL_NO_SURFACE) {
            throw new RuntimeException("eglCreatePbufferSurface failed");
        }
        if (!EGL14.eglMakeCurrent(display, surface, surface, context)) {
            throw new RuntimeException("eglMakeCurrent failed");
        }
    }

    private void initGl() {
        int[] ids = new int[1];
        GLES20.glGenTextures(1, ids, 0);
        fboTexId = ids[0];
        GLES20.glBindTexture(GLES20.GL_TEXTURE_2D, fboTexId);
        GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_MIN_FILTER, GLES20.GL_NEAREST);
        GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_MAG_FILTER, GLES20.GL_NEAREST);
        GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_WRAP_S, GLES20.GL_CLAMP_TO_EDGE);
        GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_WRAP_T, GLES20.GL_CLAMP_TO_EDGE);
        GLES20.glTexImage2D(GLES20.GL_TEXTURE_2D, 0, GLES20.GL_RGBA, fboW, fboH, 0,
                GLES20.GL_RGBA, GLES20.GL_UNSIGNED_BYTE, null);
        GLES20.glBindTexture(GLES20.GL_TEXTURE_2D, 0);

        GLES20.glGenFramebuffers(1, ids, 0);
        fboId = ids[0];
        GLES20.glBindFramebuffer(GLES20.GL_FRAMEBUFFER, fboId);
        GLES20.glFramebufferTexture2D(GLES20.GL_FRAMEBUFFER, GLES20.GL_COLOR_ATTACHMENT0,
                GLES20.GL_TEXTURE_2D, fboTexId, 0);
        int status = GLES20.glCheckFramebufferStatus(GLES20.GL_FRAMEBUFFER);
        if (status != GLES20.GL_FRAMEBUFFER_COMPLETE) {
            throw new RuntimeException("FBO incomplete: " + status);
        }
        GLES20.glBindFramebuffer(GLES20.GL_FRAMEBUFFER, 0);

        if (isEs3) {
            GLES30.glGenBuffers(2, pbos, 0);
            for (int pbo : pbos) {
                GLES30.glBindBuffer(GLES30.GL_PIXEL_PACK_BUFFER, pbo);
                GLES30.glBufferData(GLES30.GL_PIXEL_PACK_BUFFER, nv12Bytes, null, GLES30.GL_STREAM_READ);
            }
            GLES30.glBindBuffer(GLES30.GL_PIXEL_PACK_BUFFER, 0);
        } else {
            syncReadBuf = ByteBuffer.allocateDirect(nv12Bytes).order(ByteOrder.nativeOrder());
        }

        oesProgram = buildProgram(VERT_SHADER, FRAG_SHADER_OES);
        oesPosLoc = GLES20.glGetAttribLocation(oesProgram, "aPos");
        oesTexLoc = GLES20.glGetUniformLocation(oesProgram, "uTex");
        oesStMatrixLoc = GLES20.glGetUniformLocation(oesProgram, "uStMatrix");
        oesOutSizeLoc = GLES20.glGetUniformLocation(oesProgram, "uOutSize");
        oesAspectLoc = GLES20.glGetUniformLocation(oesProgram, "uAspectScale");
        oesSampleMatLoc = GLES20.glGetUniformLocation(oesProgram, "uSampleMat");

        GLES20.glPixelStorei(GLES20.GL_PACK_ALIGNMENT, 4);
    }

    int createOesTexture() {
        makeCurrent();
        int[] tex = new int[1];
        GLES20.glGenTextures(1, tex, 0);
        GLES20.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, tex[0]);
        GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_MIN_FILTER, GLES20.GL_LINEAR);
        GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_MAG_FILTER, GLES20.GL_LINEAR);
        GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_WRAP_S, GLES20.GL_CLAMP_TO_EDGE);
        GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_WRAP_T, GLES20.GL_CLAMP_TO_EDGE);
        GLES20.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, 0);
        return tex[0];
    }

    void deleteTexture(int texId) {
        if (released || texId == 0) return;
        makeCurrent();
        GLES20.glDeleteTextures(1, new int[]{texId}, 0);
    }

    long lastFrameTimestampNs() {
        return lastReadTimestampNs;
    }

    boolean renderOesToNv12(
            int oesTex,
            float[] stMatrix,
            int rawSrcW,
            int rawSrcH,
            int desiredRawRotDeg,
            long frameTimestampNs,
            byte[] dst,
            int dstOffset,
            boolean immediate) {
        if (released || dst == null || dst.length - dstOffset < nv12Bytes) return false;
        makeCurrent();
        float[] sampleMat = CameraGlTransform.computeOesSampleMatrix(desiredRawRotDeg, stMatrix);
        float[] aspect = CameraGlTransform.computeOesAspectScale(
                rawSrcW, rawSrcH, outW, outH, desiredRawRotDeg, stMatrix);

        GLES20.glBindFramebuffer(GLES20.GL_FRAMEBUFFER, fboId);
        GLES20.glViewport(0, 0, fboW, fboH);
        GLES20.glUseProgram(oesProgram);

        GLES20.glActiveTexture(GLES20.GL_TEXTURE0);
        GLES20.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, oesTex);
        GLES20.glUniform1i(oesTexLoc, 0);
        GLES20.glUniformMatrix4fv(oesStMatrixLoc, 1, false, stMatrix, 0);
        GLES20.glUniform2f(oesOutSizeLoc, outW, outH);
        GLES20.glUniform2f(oesAspectLoc, aspect[0], aspect[1]);
        GLES20.glUniformMatrix2fv(oesSampleMatLoc, 1, false, sampleMat, 0);

        drawQuad(oesPosLoc);
        GLES20.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, 0);
        boolean ready = readFbo(frameTimestampNs, dst, dstOffset, immediate);
        GLES20.glBindFramebuffer(GLES20.GL_FRAMEBUFFER, 0);
        return ready;
    }

    private void drawQuad(int posLoc) {
        quadBuf.position(0);
        GLES20.glEnableVertexAttribArray(posLoc);
        GLES20.glVertexAttribPointer(posLoc, 2, GLES20.GL_FLOAT, false, 0, quadBuf);
        GLES20.glDrawArrays(GLES20.GL_TRIANGLE_STRIP, 0, 4);
        GLES20.glDisableVertexAttribArray(posLoc);
    }

    private boolean readFbo(long frameTimestampNs, byte[] dst, int dstOffset, boolean immediate) {
        if (!isEs3 || pbos[0] == 0) {
            if (syncReadBuf == null) {
                syncReadBuf = ByteBuffer.allocateDirect(nv12Bytes).order(ByteOrder.nativeOrder());
            }
            syncReadBuf.clear();
            GLES20.glReadPixels(0, 0, fboW, fboH, GLES20.GL_RGBA, GLES20.GL_UNSIGNED_BYTE, syncReadBuf);
            syncReadBuf.position(0);
            syncReadBuf.get(dst, dstOffset, nv12Bytes);
            lastReadTimestampNs = frameTimestampNs;
            return true;
        }
        int cur = pboIndex;
        int prev = 1 - pboIndex;
        GLES30.glBindBuffer(GLES30.GL_PIXEL_PACK_BUFFER, pbos[cur]);
        GLES30.glReadPixels(0, 0, fboW, fboH, GLES20.GL_RGBA, GLES20.GL_UNSIGNED_BYTE, 0);
        pboTimestamps[cur] = frameTimestampNs;

        boolean ok = false;
        if (immediate) {
            ByteBuffer mapped = (ByteBuffer) GLES30.glMapBufferRange(
                    GLES30.GL_PIXEL_PACK_BUFFER, 0, nv12Bytes, GLES30.GL_MAP_READ_BIT);
            if (mapped != null) {
                mapped.get(dst, dstOffset, nv12Bytes);
                GLES30.glUnmapBuffer(GLES30.GL_PIXEL_PACK_BUFFER);
                lastReadTimestampNs = pboTimestamps[cur];
                ok = true;
            }
            pboPrimed = false;
            pboTimestamps[0] = pboTimestamps[1] = 0L;
        } else {
            if (pboPrimed) {
                GLES30.glBindBuffer(GLES30.GL_PIXEL_PACK_BUFFER, pbos[prev]);
                ByteBuffer mapped = (ByteBuffer) GLES30.glMapBufferRange(
                        GLES30.GL_PIXEL_PACK_BUFFER, 0, nv12Bytes, GLES30.GL_MAP_READ_BIT);
                if (mapped != null) {
                    mapped.get(dst, dstOffset, nv12Bytes);
                    GLES30.glUnmapBuffer(GLES30.GL_PIXEL_PACK_BUFFER);
                    lastReadTimestampNs = pboTimestamps[prev];
                    ok = true;
                }
            } else {
                pboPrimed = true;
            }
            pboIndex = prev;
        }
        GLES30.glBindBuffer(GLES30.GL_PIXEL_PACK_BUFFER, 0);
        return ok;
    }

    private void makeCurrent() {
        if (display != EGL14.EGL_NO_DISPLAY && context != EGL14.EGL_NO_CONTEXT && surface != EGL14.EGL_NO_SURFACE) {
            if (!context.equals(EGL14.eglGetCurrentContext())) {
                EGL14.eglMakeCurrent(display, surface, surface, context);
            }
        }
    }

    void release() {
        if (released) return;
        released = true;
        pboPrimed = false;
        pboIndex = 0;
        pboTimestamps[0] = pboTimestamps[1] = 0L;
        lastReadTimestampNs = 0L;
        if (display != EGL14.EGL_NO_DISPLAY && eglInitialized) {
            if (context != EGL14.EGL_NO_CONTEXT && surface != EGL14.EGL_NO_SURFACE
                    && EGL14.eglMakeCurrent(display, surface, surface, context)) {
                if (pbos[0] != 0 || pbos[1] != 0) {
                    GLES30.glDeleteBuffers(2, pbos, 0);
                    pbos[0] = pbos[1] = 0;
                }
                if (fboId != 0) {
                    GLES20.glDeleteFramebuffers(1, new int[]{fboId}, 0);
                    fboId = 0;
                }
                if (fboTexId != 0) {
                    GLES20.glDeleteTextures(1, new int[]{fboTexId}, 0);
                    fboTexId = 0;
                }
                if (oesProgram != 0) {
                    GLES20.glDeleteProgram(oesProgram);
                    oesProgram = 0;
                }
            }
            EGL14.eglMakeCurrent(display, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT);
            if (surface != EGL14.EGL_NO_SURFACE) {
                EGL14.eglDestroySurface(display, surface);
                surface = EGL14.EGL_NO_SURFACE;
            }
            if (context != EGL14.EGL_NO_CONTEXT) {
                EGL14.eglDestroyContext(display, context);
                context = EGL14.EGL_NO_CONTEXT;
            }
            EGL14.eglTerminate(display);
        }
        eglInitialized = false;
        display = EGL14.EGL_NO_DISPLAY;
        syncReadBuf = null;
    }

    private static int buildProgram(String vertSrc, String fragSrc) {
        int vs = compileShader(GLES20.GL_VERTEX_SHADER, vertSrc);
        int fs;
        try {
            fs = compileShader(GLES20.GL_FRAGMENT_SHADER, fragSrc);
        } catch (RuntimeException e) {
            GLES20.glDeleteShader(vs);
            throw e;
        }
        int prog = GLES20.glCreateProgram();
        GLES20.glAttachShader(prog, vs);
        GLES20.glAttachShader(prog, fs);
        GLES20.glLinkProgram(prog);
        int[] link = new int[1];
        GLES20.glGetProgramiv(prog, GLES20.GL_LINK_STATUS, link, 0);
        GLES20.glDeleteShader(vs);
        GLES20.glDeleteShader(fs);
        if (link[0] == 0) {
            String log = GLES20.glGetProgramInfoLog(prog);
            GLES20.glDeleteProgram(prog);
            Log.e(TAG, "GL program link failed: " + log);
            throw new RuntimeException("GL program link failed: " + log);
        }
        return prog;
    }

    private static int compileShader(int type, String src) {
        int s = GLES20.glCreateShader(type);
        GLES20.glShaderSource(s, src);
        GLES20.glCompileShader(s);
        int[] compiled = new int[1];
        GLES20.glGetShaderiv(s, GLES20.GL_COMPILE_STATUS, compiled, 0);
        if (compiled[0] == 0) {
            String log = GLES20.glGetShaderInfoLog(s);
            GLES20.glDeleteShader(s);
            Log.e(TAG, "GL shader compile failed: " + log);
            throw new RuntimeException("GL shader compile failed: " + log);
        }
        return s;
    }
}
