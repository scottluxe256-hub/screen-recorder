package com.ishaq.recorder;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.media.projection.MediaProjectionManager;
import android.os.Bundle;

public class ProjectionPromptActivity extends Activity {
    private static final int REQ_PROJECTION = 201;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        MediaProjectionManager mpm =
                (MediaProjectionManager) getSystemService(Context.MEDIA_PROJECTION_SERVICE);
        startActivityForResult(mpm.createScreenCaptureIntent(), REQ_PROJECTION);
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode == REQ_PROJECTION) {
            Intent serviceIntent = new Intent(this, RecorderService.class);
            if (resultCode == RESULT_OK && data != null) {
                serviceIntent.setAction(RecorderService.ACTION_PROJECTION_READY);
                serviceIntent.putExtra(RecorderService.EXTRA_RESULT_CODE, resultCode);
                serviceIntent.putExtra(RecorderService.EXTRA_RESULT_DATA, data);
            } else {
                serviceIntent.setAction(RecorderService.ACTION_PROJECTION_DENIED);
            }
            startService(serviceIntent);
        }
        finish();
    }
}
