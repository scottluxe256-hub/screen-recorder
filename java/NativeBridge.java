package com.ishaq.recorder;

import android.view.Surface;
import java.nio.ByteBuffer;

public final class NativeBridge {
    static {
        System.loadLibrary("recorder");
    }

    private NativeBridge() {}

    public static native Surface nativePrepareVideo(
            int fd,
            int width,
            int height,
            int fps,
            int videoBitrate
    );

    public static native boolean nativeConfigureAudio(
            boolean enable,
            int sampleRate,
            int channelCount,
            int audioBitrate
    );

    public static native void nativePushAudio(ByteBuffer directBuffer, int length, long ptsUs);

    public static native void nativeStop();
}
