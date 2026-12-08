package org.dinerolabs.qualification;

import android.app.Activity;
import android.app.Instrumentation;
import android.content.Context;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.os.Bundle;
import java.io.File;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;

/** Launch the real native NodeCore driver as the Android app under test. */
public class DriverInstrumentation extends Instrumentation {
    @Override public void onCreate(Bundle args) {
        super.onCreate(args);
        start();
    }

    private static void copy(InputStream in, OutputStream out) throws Exception {
        byte[] bytes = new byte[8192];
        int count;
        while ((count = in.read(bytes)) >= 0) {
            out.write(bytes, 0, count);
            out.flush();
        }
    }

    @Override public void onStart() {
        Context app = getTargetContext();
        Bundle result = new Bundle();
        int status = Activity.RESULT_CANCELED;
        try (LocalServerSocket server = new LocalServerSocket(app.getPackageName() + ".wallet");
             LocalSocket link = server.accept()) {
            String lib = app.getApplicationInfo().nativeLibraryDir;
            ProcessBuilder builder = new ProcessBuilder(lib + "/libshielded_wallet_driver.so");
            builder.environment().put("LD_LIBRARY_PATH", lib);
            builder.redirectError(ProcessBuilder.Redirect.appendTo(new File(app.getFilesDir(), "driver.log")));
            Process child = builder.start();
            try {
                OutputStream replies = link.getOutputStream();
                replies.write("DINERO-FIXTURE-1\n".getBytes(StandardCharsets.US_ASCII));
                replies.flush();
                Thread requests = new Thread(() -> {
                    try (OutputStream stdin = child.getOutputStream()) {
                        copy(link.getInputStream(), stdin);
                    } catch (Exception ignored) { /* The client closes after Stop. */ }
                });
                requests.setDaemon(true);
                requests.start();
                copy(child.getInputStream(), replies);
                if (child.waitFor() == 0) status = Activity.RESULT_OK;
            } finally {
                child.destroy();
            }
        } catch (Exception error) {
            result.putString("error", error.toString());
        }
        finish(status, result);
    }
}
