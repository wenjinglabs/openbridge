package ob;

import java.io.*;
import android.os.Debug;

public final class Bench {
    private static native int arch();
    private static native int add(int x, int y);
    private static native int mix(int x);
    private static native int chars(String text);
    private static native int bytes(byte[] block);
    private static native int floats(float[] block);

    static final String TEXT = "OpenBridge \u0000 \u4e2d\u6587 \ud83c\udf0a Android";
    static final String[] NAMES = {"add", "mix", "chars", "bytes", "floats"};
    static final int[] CALLS = {65536, 2048, 16384, 1025, 1025};
    static final byte[] B = new byte[4096];
    static final float[] F = new float[1024];
    static volatile int sink;

    static void check(boolean value, String label) {
        if (!value) throw new AssertionError(label);
    }

    static boolean mapped(String lib) throws IOException {
        try (BufferedReader r = new BufferedReader(new FileReader("/proc/self/maps"))) {
            for (String s; (s = r.readLine()) != null; )
                if (s.endsWith("/" + lib)) return true;
        }
        return false;
    }

    static int reference(int x, int n) {
        for (int i = 0; i < n * 256; ++i) {
            x ^= x << 13;
            x ^= x >>> 17;
            x ^= x << 5;
        }
        return x;
    }

    static void batch(int k, int index, int mixResult, PrintWriter out) {
        int n = CALLS[k], value = 17;
        if (k == 3) for (int i = 0; i < B.length; ++i) B[i] = (byte)i;
        if (k == 4) for (int i = 0; i < F.length; ++i) F[i] = i;
        long begin = System.nanoTime();
        switch (k) {
            case 0: for (int i = 0; i < n; ++i) value = add(value, i & 31); break;
            case 1: for (int i = 0; i < n; ++i) value = mix(value); break;
            case 2: for (int i = 0; i < n; ++i) value += chars(TEXT); break;
            case 3: for (int i = 0; i < n; ++i) value += bytes(B); break;
            case 4: for (int i = 0; i < n; ++i) value += floats(F); break;
        }
        long ns = System.nanoTime() - begin;
        sink = value;
        if (k == 0) check(value == 17 + n / 32 * 496, "add");
        if (k == 1) check(value == mixResult, "mix");
        if (k == 2) check(value == 17 + n * ('O' + 'd' + TEXT.length()), "chars");
        if (k == 3) {
            int sum = 17;
            for (int i = 1; i <= n; ++i) sum += (i*3 & 255) + ((i*3 - 1) & 255);
            check(value == sum, "byte return");
            for (int i = 0; i < B.length; ++i) check(B[i] == (byte)(i + n*3), "bytes");
        }
        if (k == 4) {
            check(value == 17 + n * (n+1) / 2, "float return");
            for (int i = 0; i < F.length; ++i) check(F[i] == i + n*0.25f, "floats");
        }
        if (index >= 0) out.println("B " + NAMES[k] + " " + index + " " + n + " " + ns + " " + value);
    }

    static void run(int samples, int offset, PrintWriter out) throws Exception {
        int mixResult = reference(17, CALLS[1]);
        long before = Debug.getPss();
        long begin = System.nanoTime();
        System.loadLibrary("obwork");
        int isa = arch();
        long load = System.nanoTime() - begin;
        out.println("LOAD " + load + " " + isa + " " + mapped("libopenbridge.so") + " " +
                    mapped("libndk_translation.so") + " " + mapped("libhoudini.so") + " " +
                    before + " " + android.os.Process.myPid());
        for (int s = -6; s < samples; ++s)
            for (int j = 0; j < NAMES.length; ++j)
                batch((j + offset + s + 10) % NAMES.length, s, mixResult, out);
        System.gc();
        Thread.sleep(100);
        out.println("PSS " + Debug.getPss());
    }
}
