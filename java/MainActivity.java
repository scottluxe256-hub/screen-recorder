package com.ishaq.recorder;

import android.Manifest;
import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.media.projection.MediaProjectionManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.provider.Settings;
import android.widget.Toast;

import java.util.ArrayList;
import java.util.List;

public class MainActivity extends Activity {
    private static final int REQ_OVERLAY = 101;
    private static final int REQ_PERMISSIONS = 102;
    private static final int REQ_MEDIA_PROJECTION = 103;

    private boolean waitingOverlay = false;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        checkFlow();
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (waitingOverlay) {
            waitingOverlay = false;
            if (Settings.canDrawOverlays(this)) {
                checkFlow();
            } else {
                Toast.makeText(this, "Izin overlay wajib aktif untuk tombol melayang", Toast.LENGTH_SHORT).show();
                finish();
            }
        }
    }

    private void checkFlow() {
        // 1. Cek izin tombol melayang (System Alert Window)
        if (!Settings.canDrawOverlays(this)) {
            waitingOverlay = true;
            Toast.makeText(this, "Aktifkan 'Tampilkan di atas aplikasi lain'", Toast.LENGTH_LONG).show();
            Intent intent = new Intent(
                    Settings.ACTION_MANAGE_OVERLAY_PERMISSION,
                    Uri.parse("package:" + getPackageName())
            );
            startActivityForResult(intent, REQ_OVERLAY);
            return;
        }

        // 2. Cek izin Audio Internal & Notifikasi (Android 13+)
        List<String> needed = new ArrayList<>();
        if (checkSelfPermission(Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED) {
            needed.add(Manifest.permission.RECORD_AUDIO);
        }
        if (Build.VERSION.SDK_INT >= 33 &&
                checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED) {
            needed.add(Manifest.permission.POST_NOTIFICATIONS);
        }

        if (!needed.isEmpty()) {
            requestPermissions(needed.toArray(new String[0]), REQ_PERMISSIONS);
            return;
        }

        // 3. Minta izin tangkap layar MediaProjection
        MediaProjectionManager mpm =
                (MediaProjectionManager) getSystemService(Context.MEDIA_PROJECTION_SERVICE);
        startActivityForResult(mpm.createScreenCaptureIntent(), REQ_MEDIA_PROJECTION);
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode == REQ_PERMISSIONS) {
            if (checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED) {
                checkFlow();
            } else {
                Toast.makeText(this, "Izin audio dibutuhkan untuk rekam suara internal", Toast.LENGTH_SHORT).show();
                finish();
            }
        }
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode == REQ_MEDIA_PROJECTION) {
            if (resultCode == RESULT_OK && data != null) {
                Intent serviceIntent = new Intent(this, RecorderService.class);
                serviceIntent.setAction(RecorderService.ACTION_INIT);
                serviceIntent.putExtra(RecorderService.EXTRA_RESULT_CODE, resultCode);
                serviceIntent.putExtra(RecorderService.EXTRA_RESULT_DATA, data);
                startForegroundService(serviceIntent);
            } else {
                Toast.makeText(this, "Izin tangkap layar dibatalkan", Toast.LENGTH_SHORT).show();
            }
            finish();
        }
    }
}
