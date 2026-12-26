package ob;

import java.io.BufferedReader;
import java.io.FileReader;
import java.io.PrintWriter;
import java.util.Arrays;

// Each row times a complete Java -> native -> Java call, including all JNI
// services. The size is UTF-16 units for text and bytes for array transfers.
public final class Transfer {
    private static native int arch();
    private static native int chars(String s);
    private static native int scan(String s);
    private static native int utf(String s);
    private static native int text(String s, int n);
    private static native int region(byte[] a, int n);
    private static native int elements(byte[] a, int op);
    private static native int badRange(String s, byte[] a, boolean text);
    private static native int hold(String s);
    private static native int reject(String s, int mode);
    private static native int borrowBatch(byte[] a);

    private static final int[] SIZES = {0, 1, 15, 16, 31, 32, 4095, 4096, 4097, 16383, 16384, 16385, 65536};
    private static final String[] NAMES = {"chars", "utf", "text", "region", "read", "write", "repeat", "scan", "ascii"};
    private static final int WARMUP = 4;

    private static boolean mapped() throws Exception {
        try (BufferedReader r = new BufferedReader(new FileReader("/proc/self/maps"))) {
            for (String line; (line = r.readLine()) != null; )
                if (line.endsWith("/libopenbridge.so")) return true;
        }
        return false;
    }

    private static void check(boolean ok) {
        if (!ok) throw new AssertionError("bad JNI result");
    }

    private static int collect(String s) throws InterruptedException {
        Thread gc = new Thread(System::gc);
        gc.start();
        int result = chars(s);
        gc.join();
        return result;
    }

    private static String makeText(int n) {
        char[] buf = new char[n];
        String pattern = "B\u0000\u07ff\u0800中文x";
        for (int i = 0; i < n; ++i) buf[i] = pattern.charAt(i % pattern.length());
        return new String(buf);
    }

    private static int expectedText(String s, boolean utf) {
        int n = s.length();
        if (n == 0) return 0;
        if (!utf) return n + s.charAt(0) + s.charAt(n - 1);
        int bytes = 0;
        for (int i = 0; i < n; ++i) {
            int c = s.charAt(i);
            bytes += c > 0 && c < 128 ? 1 : c < 2048 ? 2 : 3;
        }
        int last = s.charAt(n - 1);
        return bytes + s.charAt(0) + (last > 0 && last < 128 ? last : 128 + (last & 63));
    }

    private static void trial(PrintWriter out, int kind, int n, int samples, int calls) {
        boolean timed = samples > 0;
        boolean mutates = (kind == 3 || kind == 5) && n != 0;
        int offset = kind == 3 ? 1 : 0;
        int middle = n / 2 + offset;
        boolean string = kind < 3 || kind >= 7;
        byte[] a = new byte[string ? 0 : n + 2 * offset];
        for (int i = 0; i < a.length; ++i) a[i] = (byte)(19 * i + 42);
        byte[] expected = a.clone();
        String s = kind == 8 ? "A".repeat(n) : string ? makeText(n) : "";
        int fixed = kind == 7 ? s.hashCode() : string ? expectedText(s, kind == 1)
                : n == 0 ? 0 : (expected[middle] & 255) * (kind == 6 ? 2 : 1);
        for (int sample = timed ? -WARMUP : 0; sample < (timed ? samples : 1); ++sample) {
            int got = 0;
            long begin = System.nanoTime();
            switch (kind) {
                case 0: case 8: for (int i = 0; i < calls; ++i) got += chars(s); break;
                case 1: for (int i = 0; i < calls; ++i) got += utf(s); break;
                case 2: for (int i = 0; i < calls; ++i) got += text(s, n); break;
                case 3: for (int i = 0; i < calls; ++i) got += region(a, n); break;
                case 7: for (int i = 0; i < calls; ++i) got += scan(s); break;
                default: for (int i = 0; i < calls; ++i) got += elements(a, kind - 4);
            }
            long elapsed = System.nanoTime() - begin;
            int want = fixed * calls;
            if (mutates) {
                int old = expected[middle] & 255;
                want = old * (calls / 2) + (old ^ 1) * ((calls + 1) / 2);
                expected[middle] ^= calls & 1;
            }
            if (want != got || !Arrays.equals(a, expected))
                throw new AssertionError(NAMES[kind] + " " + n + " " + got + "/" + want);
            if (timed && sample >= 0)
                out.println("B " + NAMES[kind] + " " + n + " " + calls + " " + sample + " " + elapsed);
        }
    }

    private static void boundaries(PrintWriter out, boolean negative) {
        byte[] a = {88};
        try {
            badRange("a", a, true);
            throw new AssertionError("missing string exception");
        } catch (StringIndexOutOfBoundsException expected) {}
        try {
            badRange("a", a, false);
            throw new AssertionError("missing array exception");
        } catch (ArrayIndexOutOfBoundsException expected) {}
        check(a[0] == 88);
        String longText = makeText(65536);
        check(hold(longText) == 2 * expectedText(longText, false));
        String late = "x".repeat(65535) + "汉";
        check(hold(late) == 2 * expectedText(late, false) && scan(late) == late.hashCode());
        if (negative) {
            byte[] batch = new byte[65536];
            check(borrowBatch(batch) == 12 && batch[0] == 0);
            for (int mode = 0; mode < 3; ++mode) {
                try {
                    reject(longText, mode);
                    throw new AssertionError("unrejected string loan " + mode);
                } catch (IllegalStateException expected) {
                    check(mode < 2 && expected.getMessage().contains(mode == 0 ? "destination" : "source"));
                } catch (StringIndexOutOfBoundsException expected) {
                    check(mode == 2);
                }
                check(longText.equals(makeText(longText.length())) && scan(longText) == longText.hashCode());
            }
            out.println("REJECT OK");
        }
        for (int n : new int[]{4194303, 4194304}) {
            trial(out, 0, n / 2, 0, 1);
            for (int kind = 4; kind <= 6; ++kind) trial(out, kind, n, 0, 1);
        }
        out.println("BOUNDS OK");
    }

    public static void main(String[] args) throws Exception {
        int offset = Integer.parseInt(args[0]);
        int samples = Integer.parseInt(args[1]);
        boolean arm = args[2].equals("arm");
        System.loadLibrary("obtransfer");
        int isa = arch();
        check(isa == (arm ? 64 : 86) && mapped() == arm);
        PrintWriter out = new PrintWriter(System.out);
        out.println("ISA " + isa);
        boundaries(out, arm && args.length > 3 && args[3].equals("verify"));
        System.gc();
        for (int i = 0; i < SIZES.length; ++i) {
            int n = SIZES[(i + offset) % SIZES.length];
            for (int j = 0; j < NAMES.length; ++j) {
                int k = (j + i + offset) % NAMES.length;
                if ((k == 1 && n > 4096) || ((k == 2 || k == 3) && n > 4097)) continue;
                int calls = n <= 32 ? 2049 : n <= 4097 ? (k == 1 ? 65 : 513) : 65;
                if (k == 7 && n > 32) calls = n <= 4097 ? 9 : 1;
                trial(out, k, n, samples, calls);
            }
        }
        out.println("DONE");
        out.flush();
    }
}
