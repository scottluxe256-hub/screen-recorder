package com.ishaq.recorder;

import android.graphics.SurfaceTexture;
import java.nio.ByteBuffer;

public final class NativeBridge {
    static {
        System.loadLibrary("recorder");
    }

    private NativeBridge() {}

    public static native int nativePrepareVideo(
            int fd,
            int encW,
            int encH,
            int orientationDegrees,
            boolean rotate90,
            int fps,
            int videoBitrate
    );

    public static native boolean nativeConfigureAudio(
            boolean enable,
            int sampleRate,
            int channelCount,
            int audioBitrate
    );

    public static native void nativeAttachSurfaceTexture(SurfaceTexture surfaceTexture);

    public static native void nativeOnFrameAvailable();

    public static native void nativePushAudio(ByteBuffer directBuffer, int length, long ptsUs);

    public static native void nativeStop();
}
