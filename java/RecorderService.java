package com.ishaq.recorder;

import android.app.Activity;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.ContentResolver;
import android.content.ContentValues;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.graphics.SurfaceTexture;
import android.hardware.display.DisplayManager;
import android.hardware.display.VirtualDisplay;
import android.media.AudioAttributes;
import android.media.AudioFormat;
import android.media.AudioPlaybackCaptureConfiguration;
import android.media.AudioRecord;
import android.media.projection.MediaProjection;
import android.media.projection.MediaProjectionManager;
import android.net.Uri;
import android.os.Build;
import android.os.Environment;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.IBinder;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.os.Process;
import android.provider.MediaStore;
import android.view.Surface;
import android.widget.Toast;

import java.nio.ByteBuffer;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;

public class RecorderService extends Service {
    public static final String ACTION_INIT = "com.ishaq.recorder.ACTION_INIT";
    public static final String ACTION_STOP_RECORDING = "com.ishaq.recorder.ACTION_STOP_RECORDING";
    public static final String ACTION_EXIT = "com.ishaq.recorder.ACTION_EXIT";

    public static final String EXTRA_RESULT_CODE = "result_code";
    public static final String EXTRA_RESULT_DATA = "result_data";

    private static final String CHANNEL_ID = "vpu_recorder_channel";
    private static final int NOTIF_ID = 1001;

    // Parameter final sesuai VPU Unisoc OMX.sprd.h265.encoder
    private static final int CANVAS_W = 1600;
    private static final int CANVAS_H = 896;
    private static final int GAME_W = 1600;
    private static final int GAME_H = 720;
    private static final int TARGET_FPS = 60;
    private static final int VIDEO_BITRATE = 25_000_000; // 25 Mbps VBR
    private static final int CHANNEL_COUNT = 2;
    private static final int AUDIO_BITRATE = 256_000; // 256 kbps AAC-LC

    private MediaProjection mediaProjection;
    private FloatingButton floatingButton;
    private NotificationManager notificationManager;
    private final Handler mainHandler = new Handler(Looper.getMainLooper());

    private volatile boolean isRecording = false;
    private Uri currentVideoUri;
    private VirtualDisplay virtualDisplay;
    private SurfaceTexture surfaceTexture;
    private Surface inputSurface;
    private HandlerThread frameThread;
    private AudioRecord audioRecord;
    private int audioReadChunkSize = 4096;
    private Thread audioThread;

    @Override
    public void onCreate() {
        super.onCreate();
        notificationManager = (NotificationManager) getSystemService(Context.NOTIFICATION_SERVICE);
        createNotificationChannel();
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        if (intent == null || intent.getAction() == null) {
            return START_NOT_STICKY;
        }

        String action = intent.getAction();
        if (ACTION_INIT.equals(action)) {
            startForegroundWithType(buildNotification(false));

            int resultCode = intent.getIntExtra(EXTRA_RESULT_CODE, Activity.RESULT_CANCELED);
            Intent resultData = intent.getParcelableExtra(EXTRA_RESULT_DATA);
            if (resultCode != Activity.RESULT_OK || resultData == null) {
                stopSelf();
                return START_NOT_STICKY;
            }

            if (mediaProjection != null) {
                mediaProjection.stop();
            }

            MediaProjectionManager mpm =
                    (MediaProjectionManager) getSystemService(Context.MEDIA_PROJECTION_SERVICE);
            mediaProjection = mpm.getMediaProjection(resultCode, resultData);
            if (mediaProjection == null) {
                stopSelf();
                return START_NOT_STICKY;
            }

            mediaProjection.registerCallback(new MediaProjection.Callback() {
                @Override
                public void onStop() {
                    if (isRecording) {
                        stopRecording();
                    }
                    cleanupAndExit();
                }
            }, mainHandler);

            if (floatingButton == null) {
                floatingButton = new FloatingButton(this, this::startRecording);
            }
            floatingButton.show();

        } else if (ACTION_STOP_RECORDING.equals(action)) {
            if (isRecording) {
                stopRecording();
            }
        } else if (ACTION_EXIT.equals(action)) {
            if (isRecording) {
                stopRecording();
            }
            cleanupAndExit();
        }

        return START_NOT_STICKY;
    }

    private void startRecording() {
        if (isRecording || mediaProjection == null) return;

        try {
            // 1. Inisialisasi AudioRecord dulu & cari sample rate yang didukung HAL Unisoc
            int actualSampleRate = initAudioRecord();

            // 2. Buat file MP4 tujuan di MediaStore
            ContentResolver resolver = getContentResolver();
            String timestamp = new SimpleDateFormat("yyyyMMdd_HHmmss", Locale.US).format(new Date());
            ContentValues values = new ContentValues();
            values.put(MediaStore.Video.Media.DISPLAY_NAME, "VPU_" + timestamp + ".mp4");
            values.put(MediaStore.Video.Media.MIME_TYPE, "video/mp4");
            values.put(MediaStore.Video.Media.RELATIVE_PATH,
                    Environment.DIRECTORY_MOVIES + "/VPU_Recorder");
            values.put(MediaStore.Video.Media.IS_PENDING, 1);

            currentVideoUri = resolver.insert(MediaStore.Video.Media.EXTERNAL_CONTENT_URI, values);
            if (currentVideoUri == null) {
                throw new IllegalStateException("Gagal membuat file di MediaStore");
            }

            ParcelFileDescriptor pfd = resolver.openFileDescriptor(currentVideoUri, "rw");
            if (pfd == null) {
                throw new IllegalStateException("ParcelFileDescriptor null");
            }

            // 3. Siapkan encoder C++ VPU H.265 + AAC-LC dengan sample rate aktual
            int fd = pfd.detachFd();
            int texId = NativeBridge.nativePrepare(
                    fd,
                    CANVAS_W, CANVAS_H,
                    GAME_W, GAME_H,
                    TARGET_FPS, VIDEO_BITRATE,
                    actualSampleRate, CHANNEL_COUNT, AUDIO_BITRATE
            );

            if (texId < 0) {
                throw new IllegalStateException("NativeBridge.nativePrepare gagal");
            }

            // 4. Hubungkan SurfaceTexture & VirtualDisplay 1600x720
            frameThread = new HandlerThread("VPU_FrameThread", Process.THREAD_PRIORITY_DISPLAY);
            frameThread.start();
            Handler frameHandler = new Handler(frameThread.getLooper());

            surfaceTexture = new SurfaceTexture(texId);
            surfaceTexture.setDefaultBufferSize(GAME_W, GAME_H);
            NativeBridge.nativeAttachSurfaceTexture(surfaceTexture);

            surfaceTexture.setOnFrameAvailableListener(st -> {
                if (isRecording) {
                    NativeBridge.nativeOnFrameAvailable();
                }
            }, frameHandler);

            inputSurface = new Surface(surfaceTexture);

            int densityDpi = getResources().getDisplayMetrics().densityDpi;
            virtualDisplay = mediaProjection.createVirtualDisplay(
                    "VPU_ZeroCopy_Display",
                    GAME_W,
                    GAME_H,
                    densityDpi,
                    DisplayManager.VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR,
                    inputSurface,
                    null,
                    frameHandler
            );

            // 5. Mulai tangkap audio & video bersamaan
            isRecording = true;
            audioRecord.startRecording();
            startAudioThread();

            notificationManager.notify(NOTIF_ID, buildNotification(true));

        } catch (Exception e) {
            e.printStackTrace();
            cleanupFailedStart();
            Toast.makeText(this, "Gagal mulai rekam: " + e.getMessage(), Toast.LENGTH_LONG).show();
            if (floatingButton != null) {
                floatingButton.show();
            }
        }
    }

    private int initAudioRecord() {
        AudioPlaybackCaptureConfiguration captureConfig =
                new AudioPlaybackCaptureConfiguration.Builder(mediaProjection)
                        .addMatchingUsage(AudioAttributes.USAGE_GAME)
                        .addMatchingUsage(AudioAttributes.USAGE_MEDIA)
                        .addMatchingUsage(AudioAttributes.USAGE_UNKNOWN)
                        .build();

        int[] candidateRates = {48000, 44100};
        for (int rate : candidateRates) {
            int minBufSize = AudioRecord.getMinBufferSize(
                    rate,
                    AudioFormat.CHANNEL_IN_STEREO,
                    AudioFormat.ENCODING_PCM_16BIT
            );
            if (minBufSize <= 0) continue;

            int chunkSize = Math.max(minBufSize, 4096);
            AudioFormat audioFormat = new AudioFormat.Builder()
                    .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                    .setSampleRate(rate)
                    .setChannelMask(AudioFormat.CHANNEL_IN_STEREO)
                    .build();

            AudioRecord candidate = new AudioRecord.Builder()
                    .setAudioFormat(audioFormat)
                    .setBufferSizeInBytes(chunkSize * 2)
                    .setAudioPlaybackCaptureConfig(captureConfig)
                    .build();

            if (candidate.getState() == AudioRecord.STATE_INITIALIZED) {
                audioRecord = candidate;
                audioReadChunkSize = chunkSize;
                return rate;
            } else {
                candidate.release();
            }
        }

        throw new IllegalStateException("Driver audio menolak konfigurasi AudioPlaybackCapture");
    }

    private void startAudioThread() {
        final int chunkSize = audioReadChunkSize;
        audioThread = new Thread(() -> {
            Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_AUDIO);
            ByteBuffer directBuf = ByteBuffer.allocateDirect(chunkSize);

            while (isRecording) {
                directBuf.clear();
                int bytesRead = audioRecord.read(directBuf, chunkSize);
                if (bytesRead > 0 && isRecording) {
                    long ptsUs = System.nanoTime() / 1000L;
                    NativeBridge.nativePushAudio(directBuf, bytesRead, ptsUs);
                }
            }
        }, "VPU_AudioThread");
        audioThread.start();
    }

    private void cleanupFailedStart() {
        isRecording = false;
        if (audioRecord != null) {
            try {
                audioRecord.release();
            } catch (Exception ignored) {}
            audioRecord = null;
        }
        if (virtualDisplay != null) {
            virtualDisplay.release();
            virtualDisplay = null;
        }
        if (inputSurface != null) {
            inputSurface.release();
            inputSurface = null;
        }
        if (surfaceTexture != null) {
            surfaceTexture.release();
            surfaceTexture = null;
        }
        if (frameThread != null) {
            frameThread.quitSafely();
            frameThread = null;
        }
        if (currentVideoUri != null) {
            try {
                getContentResolver().delete(currentVideoUri, null, null);
            } catch (Exception ignored) {}
            currentVideoUri = null;
        }
    }

    private void stopRecording() {
        if (!isRecording) return;
        isRecording = false;

        if (audioThread != null) {
            try {
                audioThread.join(1000L);
            } catch (InterruptedException ignored) {}
            audioThread = null;
        }

        if (audioRecord != null) {
            try {
                audioRecord.stop();
                audioRecord.release();
            } catch (Exception ignored) {}
            audioRecord = null;
        }

        if (virtualDisplay != null) {
            virtualDisplay.release();
            virtualDisplay = null;
        }

        if (inputSurface != null) {
            inputSurface.release();
            inputSurface = null;
        }

        if (surfaceTexture != null) {
            surfaceTexture.release();
            surfaceTexture = null;
        }

        if (frameThread != null) {
            frameThread.quitSafely();
            frameThread = null;
        }

        NativeBridge.nativeStop();

        if (currentVideoUri != null) {
            ContentValues doneValues = new ContentValues();
            doneValues.put(MediaStore.Video.Media.IS_PENDING, 0);
            getContentResolver().update(currentVideoUri, doneValues, null, null);
            currentVideoUri = null;
        }

        mainHandler.post(() -> {
            notificationManager.notify(NOTIF_ID, buildNotification(false));
            Toast.makeText(this, "Tersimpan di Movies/VPU_Recorder", Toast.LENGTH_SHORT).show();
            if (floatingButton != null) {
                floatingButton.show();
            }
        });
    }

    private void cleanupAndExit() {
        if (floatingButton != null) {
            floatingButton.destroy();
            floatingButton = null;
        }
        if (mediaProjection != null) {
            mediaProjection.stop();
            mediaProjection = null;
        }
        stopForeground(STOP_FOREGROUND_REMOVE);
        stopSelf();
    }

    private void startForegroundWithType(Notification notification) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            startForeground(
                    NOTIF_ID,
                    notification,
                    ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION
            );
        } else {
            startForeground(NOTIF_ID, notification);
        }
    }

    private Notification buildNotification(boolean recording) {
        Intent contentIntent = new Intent(this, RecorderService.class);
        contentIntent.setAction(recording ? ACTION_STOP_RECORDING : ACTION_EXIT);
        PendingIntent pendingIntent = PendingIntent.getService(
                this,
                recording ? 1 : 2,
                contentIntent,
                PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE
        );

        Notification.Builder builder = new Notification.Builder(this, CHANNEL_ID)
                .setSmallIcon(R.drawable.ic_rec)
                .setOngoing(true)
                .setOnlyAlertOnce(true)
                .setContentIntent(pendingIntent);

        if (recording) {
            builder.setContentTitle("Sedang Merekam (HEVC 60fps • 25 Mbps)")
                    .setContentText("Ketuk notifikasi ini untuk berhenti & simpan video");
        } else {
            builder.setContentTitle("VPU Recorder Siaga")
                    .setContentText("Tombol melayang aktif • Ketuk di sini untuk keluar");
        }

        return builder.build();
    }

    private void createNotificationChannel() {
        NotificationChannel channel = new NotificationChannel(
                CHANNEL_ID,
                "VPU Screen Recorder",
                NotificationManager.IMPORTANCE_LOW
        );
        channel.setSound(null, null);
        channel.enableVibration(false);
        notificationManager.createNotificationChannel(channel);
    }

    @Override
    public void onDestroy() {
        if (isRecording) {
            stopRecording();
        }
        if (floatingButton != null) {
            floatingButton.destroy();
        }
        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }
}
