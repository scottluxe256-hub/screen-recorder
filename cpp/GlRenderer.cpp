#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <android/native_window.h>
#include <android/surface_texture.h>
#include <android/surface_texture_jni.h>
#include <android/log.h>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <future>
#include <cstdint>

#ifndef EGL_RECORDABLE_ANDROID
#define EGL_RECORDABLE_ANDROID 0x3142
#endif

#define GL_TAG "VPU_GlRenderer"
#define GL_LOGI(...) __android_log_print(ANDROID_LOG_INFO, GL_TAG, __VA_ARGS__)
#define GL_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, GL_TAG, __VA_ARGS__)

namespace {
const char* kVertexShader = R"(
#version 100
attribute vec2 aPos;
attribute vec2 aTexCoord;
uniform mat4 uTexMatrix;
varying vec2 vTexCoord;
void main() {
    gl_Position = vec4(aPos, 0.0, 1.0);
    vTexCoord = (uTexMatrix * vec4(aTexCoord, 0.0, 1.0)).xy;
}
)";

const char* kFragmentShader = R"(
#version 100
#extension GL_OES_EGL_image_external : require
precision mediump float;
varying vec2 vTexCoord;
uniform samplerExternalOES uTex;
void main() {
    gl_FragColor = texture2D(uTex, vTexCoord);
}
)";

const GLfloat kQuadVertices[] = {
    // X,     Y,     U,    V
    -1.0f, -1.0f,  0.0f, 0.0f,
     1.0f, -1.0f,  1.0f, 0.0f,
    -1.0f,  1.0f,  0.0f, 1.0f,
     1.0f,  1.0f,  1.0f, 1.0f
};
} // namespace

class GlRenderer {
public:
    GlRenderer() = default;

    ~GlRenderer() {
        release();
    }

    int init(ANativeWindow* encoderWindow, int canvasW, int canvasH, int gameW, int gameH) {
        encoderWindow_ = encoderWindow;
        canvasW_ = canvasW;
        canvasH_ = canvasH;
        gameW_ = gameW;
        gameH_ = gameH;

        std::promise<int> texPromise;
        auto texFuture = texPromise.get_future();

        renderThread_ = std::thread(&GlRenderer::renderLoop, this, std::move(texPromise));
        return texFuture.get();
    }

    void attachSurfaceTexture(JNIEnv* env, jobject jSurfaceTexture) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (surfaceTexture_) {
            ASurfaceTexture_release(surfaceTexture_);
            surfaceTexture_ = nullptr;
        }
        if (jSurfaceTexture != nullptr) {
            surfaceTexture_ = ASurfaceTexture_fromSurfaceTexture(env, jSurfaceTexture);
            GL_LOGI("ASurfaceTexture berhasil diikat ke GL thread");
        }
    }

    void notifyFrameAvailable() {
        std::lock_guard<std::mutex> lock(mutex_);
        pendingFrames_++;
        cv_.notify_one();
    }

    void release() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopRequested_) return;
            stopRequested_ = true;
            cv_.notify_all();
        }
        if (renderThread_.joinable()) {
            renderThread_.join();
        }
    }

private:
    GLuint compileShader(GLenum type, const char* src) {
        GLuint shader = glCreateShader(type);
        glShaderSource(shader, 1, &src, nullptr);
        glCompileShader(shader);
        GLint compiled = 0;
        glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
        if (!compiled) {
            char log[512];
            glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
            GL_LOGE("Shader compile error: %s", log);
            glDeleteShader(shader);
            return 0;
        }
        return shader;
    }

    bool setupEglAndGl(int& outTexId) {
        eglDisplay_ = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        if (eglDisplay_ == EGL_NO_DISPLAY) return false;
        if (!eglInitialize(eglDisplay_, nullptr, nullptr)) return false;

        const EGLint configAttribs[] = {
            EGL_RED_SIZE, 8,
            EGL_GREEN_SIZE, 8,
            EGL_BLUE_SIZE, 8,
            EGL_ALPHA_SIZE, 8,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
            EGL_RECORDABLE_ANDROID, 1,
            EGL_NONE
        };

        EGLConfig config;
        EGLint numConfigs = 0;
        if (!eglChooseConfig(eglDisplay_, configAttribs, &config, 1, &numConfigs) || numConfigs < 1) {
            GL_LOGE("eglChooseConfig gagal");
            return false;
        }

        const EGLint ctxAttribs[] = {
            EGL_CONTEXT_CLIENT_VERSION, 3,
            EGL_NONE
        };
        eglContext_ = eglCreateContext(eglDisplay_, config, EGL_NO_CONTEXT, ctxAttribs);
        if (eglContext_ == EGL_NO_CONTEXT) {
            GL_LOGE("eglCreateContext gagal");
            return false;
        }

        eglSurface_ = eglCreateWindowSurface(eglDisplay_, config, encoderWindow_, nullptr);
        if (eglSurface_ == EGL_NO_SURFACE) {
            GL_LOGE("eglCreateWindowSurface gagal");
            return false;
        }

        if (!eglMakeCurrent(eglDisplay_, eglSurface_, eglSurface_, eglContext_)) {
            GL_LOGE("eglMakeCurrent gagal");
            return false;
        }

        eglPresentationTimeANDROID_ = reinterpret_cast<PFNEGLPRESENTATIONTIMEANDROIDPROC>(
            eglGetProcAddress("eglPresentationTimeANDROID"));

        GLuint vs = compileShader(GL_VERTEX_SHADER, kVertexShader);
        GLuint fs = compileShader(GL_FRAGMENT_SHADER, kFragmentShader);
        if (!vs || !fs) return false;

        program_ = glCreateProgram();
        glAttachShader(program_, vs);
        glAttachShader(program_, fs);
        glLinkProgram(program_);
        glDeleteShader(vs);
        glDeleteShader(fs);

        GLint linked = 0;
        glGetProgramiv(program_, GL_LINK_STATUS, &linked);
        if (!linked) {
            GL_LOGE("Program link gagal");
            return false;
        }

        aPosLoc_ = glGetAttribLocation(program_, "aPos");
        aTexLoc_ = glGetAttribLocation(program_, "aTexCoord");
        uTexMatrixLoc_ = glGetUniformLocation(program_, "uTexMatrix");
        uTexLoc_ = glGetUniformLocation(program_, "uTex");

        glGenBuffers(1, &vbo_);
        glBindBuffer(GL_ARRAY_BUFFER, vbo_);
        glBufferData(GL_ARRAY_BUFFER, sizeof(kQuadVertices), kQuadVertices, GL_STATIC_DRAW);

        glGenTextures(1, &oesTexId_);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, oesTexId_);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

        outTexId = static_cast<int>(oesTexId_);
        GL_LOGI("EGL + GLES siap (Canvas %dx%d, Game %dx%d, TexID=%d)",
                canvasW_, canvasH_, gameW_, gameH_, outTexId);
        return true;
    }

    void renderLoop(std::promise<int> texPromise) {
        int texId = -1;
        if (!setupEglAndGl(texId)) {
            texPromise.set_value(-1);
            cleanupEglAndGl();
            return;
        }
        texPromise.set_value(texId);

        const int offsetX = (canvasW_ - gameW_) / 2;
        const int offsetY = (canvasH_ - gameH_) / 2; // 88px atas & bawah
        float texMatrix[16];

        while (true) {
            ASurfaceTexture* st = nullptr;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this]() { return pendingFrames_ > 0 || stopRequested_; });
                if (stopRequested_) break;
                pendingFrames_--;
                st = surfaceTexture_;
            }

            if (!st) continue;

            if (ASurfaceTexture_updateTexImage(st) != 0) {
                continue;
            }

            ASurfaceTexture_getTransformMatrix(st, texMatrix);
            int64_t timestampNs = ASurfaceTexture_getTimestamp(st);

            // 1. Bersihkan seluruh kanvas 1600x896 dengan hitam pekat (#000000)
            glViewport(0, 0, canvasW_, canvasH_);
            glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);

            // 2. Render frame game 1600x720 tepat di tengah (1:1 zero-copy)
            glViewport(offsetX, offsetY, gameW_, gameH_);
            glUseProgram(program_);

            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_EXTERNAL_OES, oesTexId_);
            glUniform1i(uTexLoc_, 0);
            glUniformMatrix4fv(uTexMatrixLoc_, 1, GL_FALSE, texMatrix);

            glBindBuffer(GL_ARRAY_BUFFER, vbo_);
            glEnableVertexAttribArray(static_cast<GLuint>(aPosLoc_));
            glVertexAttribPointer(static_cast<GLuint>(aPosLoc_), 2, GL_FLOAT, GL_FALSE,
                                  4 * sizeof(GLfloat), reinterpret_cast<void*>(0));
            glEnableVertexAttribArray(static_cast<GLuint>(aTexLoc_));
            glVertexAttribPointer(static_cast<GLuint>(aTexLoc_), 2, GL_FLOAT, GL_FALSE,
                                  4 * sizeof(GLfloat), reinterpret_cast<void*>(2 * sizeof(GLfloat)));

            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

            glDisableVertexAttribArray(static_cast<GLuint>(aPosLoc_));
            glDisableVertexAttribArray(static_cast<GLuint>(aTexLoc_));

            if (eglPresentationTimeANDROID_ && timestampNs > 0) {
                eglPresentationTimeANDROID_(eglDisplay_, eglSurface_, timestampNs);
            }
            eglSwapBuffers(eglDisplay_, eglSurface_);
        }

        cleanupEglAndGl();
    }

    void cleanupEglAndGl() {
        if (surfaceTexture_) {
            ASurfaceTexture_release(surfaceTexture_);
            surfaceTexture_ = nullptr;
        }
        if (eglDisplay_ != EGL_NO_DISPLAY) {
            eglMakeCurrent(eglDisplay_, eglSurface_, eglSurface_, eglContext_);
            if (oesTexId_) glDeleteTextures(1, &oesTexId_);
            if (vbo_) glDeleteBuffers(1, &vbo_);
            if (program_) glDeleteProgram(program_);

            eglMakeCurrent(eglDisplay_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            if (eglSurface_ != EGL_NO_SURFACE) eglDestroySurface(eglDisplay_, eglSurface_);
            if (eglContext_ != EGL_NO_CONTEXT) eglDestroyContext(eglDisplay_, eglContext_);
            eglTerminate(eglDisplay_);
        }
        if (encoderWindow_) {
            ANativeWindow_release(encoderWindow_);
            encoderWindow_ = nullptr;
        }
        eglDisplay_ = EGL_NO_DISPLAY;
        eglSurface_ = EGL_NO_SURFACE;
        eglContext_ = EGL_NO_CONTEXT;
        GL_LOGI("EGL + GLES dibersihkan");
    }

    ANativeWindow* encoderWindow_ = nullptr;
    ASurfaceTexture* surfaceTexture_ = nullptr;
    int canvasW_ = 1600;
    int canvasH_ = 896;
    int gameW_ = 1600;
    int gameH_ = 720;

    EGLDisplay eglDisplay_ = EGL_NO_DISPLAY;
    EGLContext eglContext_ = EGL_NO_CONTEXT;
    EGLSurface eglSurface_ = EGL_NO_SURFACE;
    PFNEGLPRESENTATIONTIMEANDROIDPROC eglPresentationTimeANDROID_ = nullptr;

    GLuint program_ = 0;
    GLuint vbo_ = 0;
    GLuint oesTexId_ = 0;
    GLint aPosLoc_ = -1;
    GLint aTexLoc_ = -1;
    GLint uTexMatrixLoc_ = -1;
    GLint uTexLoc_ = -1;

    std::thread renderThread_;
    std::mutex mutex_;
    std::condition_variable cv_;
    int pendingFrames_ = 0;
    bool stopRequested_ = false;
};
