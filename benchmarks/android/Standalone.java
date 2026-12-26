package ob;

import java.io.BufferedReader;
import java.io.FileReader;
import java.io.PrintWriter;

// Run the very same Bench.batch from the signed APK without an Activity or
// system-wide plugin replacement. dalvikvm does not start framework services.
public final class Standalone {
    static int callArch() throws Exception {
        java.lang.reflect.Method arch = Bench.class.getDeclaredMethod("arch");
        arch.setAccessible(true);
        return (Integer) arch.invoke(null);
    }

    static long pss() throws Exception {
        try (BufferedReader r = new BufferedReader(new FileReader("/proc/self/smaps_rollup"))) {
            for (String line; (line = r.readLine()) != null; )
                if (line.startsWith("Pss:")) return Long.parseLong(line.trim().split("\\s+")[1]);
        }
        throw new AssertionError("missing PSS");
    }

    public static void main(String[] args) throws Exception {
        int offset = Integer.parseInt(args[0]);
        int samples = Integer.parseInt(args[1]);
        boolean arm = args[2].equals("arm");
        int reference = Bench.reference(17, Bench.CALLS[1]);
        long before = pss();
        long begin = System.nanoTime();
        System.loadLibrary("obwork");
        int isa = callArch();
        long load = System.nanoTime() - begin;
        Bench.check(isa == (arm ? 64 : 86), "guest ISA");
        Bench.check(Bench.mapped("libopenbridge.so") == arm, "plugin mapping");
        PrintWriter out = new PrintWriter(System.out);
        out.println("LOAD " + load + " " + isa + " " + before);
        for (int s = -6; s < samples; ++s)
            for (int j = 0; j < Bench.NAMES.length; ++j)
                Bench.batch((j + offset + s + 10) % Bench.NAMES.length, s, reference, out);
        System.gc();
        Thread.sleep(100);
        out.println("PSS " + pss());
        out.println("DONE");
        out.flush();
    }
}
