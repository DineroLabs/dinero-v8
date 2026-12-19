package org.dinerolabs.qualification;

import android.app.Activity;
import android.app.Instrumentation;
import android.content.Context;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.os.Bundle;
import android.os.ParcelFileDescriptor;
import android.util.Log;
import java.io.File;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;

/** Load the NodeCore test library in the Android app process with its normal ABI and sandbox. */
public class DriverInstrumentation extends Instrumentation {
    private static native int runDriver(int socket, int log);

    @Override public void onCreate(Bundle args) {
        super.onCreate(args);
        start();
    }

    @Override public void onStart() {
        Context app = getTargetContext();
        Bundle result = new Bundle();
        int status = Activity.RESULT_CANCELED;
        try (LocalServerSocket server = new LocalServerSocket(app.getPackageName() + ".wallet");
             LocalSocket link = server.accept();
             ParcelFileDescriptor socket = ParcelFileDescriptor.dup(link.getFileDescriptor());
             ParcelFileDescriptor log = ParcelFileDescriptor.open(new File(app.getFilesDir(), "driver.log"),
                     ParcelFileDescriptor.MODE_CREATE | ParcelFileDescriptor.MODE_APPEND |
                     ParcelFileDescriptor.MODE_WRITE_ONLY)) {
            OutputStream replies = link.getOutputStream();
            replies.write("DINERO-FIXTURE-1\n".getBytes(StandardCharsets.US_ASCII));
            replies.flush();
            System.loadLibrary("shielded_wallet_driver");
            int exit = runDriver(socket.getFd(), log.getFd());
            result.putInt("native_exit", exit);
            if (exit == 0) status = Activity.RESULT_OK;
        } catch (Exception | LinkageError error) {
            result.putString("error", error.toString());
            Log.e("DineroQualification", app.getPackageName() + ": " + error);
        }
        finish(status, result);
    }
}
