package ob;

import android.app.Activity;
import android.app.Instrumentation;
import android.os.Bundle;
import java.io.PrintWriter;
import java.io.StringWriter;

public final class Driver extends Instrumentation {
    private Bundle options;

    @Override public void onCreate(Bundle args) {
        options = args;
        start();
    }

    @Override public void onStart() {
        Bundle result = new Bundle();
        try {
            int samples = Integer.parseInt(options.getString("samples", "11"));
            int offset = Integer.parseInt(options.getString("offset", "0"));
            if (samples < 1 || samples > 100 || offset < 0 || offset >= 5) throw new IllegalArgumentException();
            StringWriter buffer = new StringWriter();
            Bench.run(samples, offset, new PrintWriter(buffer));
            result.putString("stream", "\n" + buffer + "DONE\n");
            finish(Activity.RESULT_OK, result);
        } catch (Throwable t) {
            StringWriter trace = new StringWriter();
            t.printStackTrace(new PrintWriter(trace));
            result.putString("stream", trace.toString());
            finish(Activity.RESULT_CANCELED, result);
        }
    }
}
