// Decompile functions and their callees to a text file.
// Headless: -postScript DumpFunctions.java <out.txt> <depth> <addr> [addr...]
// @category PlayerDiving
import ghidra.app.decompiler.DecompInterface;
import ghidra.app.decompiler.DecompileResults;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;

import java.io.PrintWriter;
import java.nio.charset.StandardCharsets;
import java.util.ArrayDeque;
import java.util.HashSet;
import java.util.Set;

public class DumpFunctions extends GhidraScript {
    @Override
    protected void run() throws Exception {
        String[] args = getScriptArgs();
        PrintWriter out = new PrintWriter(args[0], StandardCharsets.UTF_8);
        int maxDepth = Integer.parseInt(args[1]);
        DecompInterface ifc = new DecompInterface();
        ifc.openProgram(currentProgram);
        ArrayDeque<Object[]> queue = new ArrayDeque<>();
        Set<Address> seen = new HashSet<>();
        for (int i = 2; i < args.length; i++) {
            Address a = toAddr(Long.decode(args[i]));
            Function f = getFunctionAt(a);
            if (f == null) f = createFunction(a, null);
            if (f != null) queue.add(new Object[] {f, 0});
        }
        while (!queue.isEmpty()) {
            Object[] item = queue.poll();
            Function f = (Function) item[0];
            int depth = (Integer) item[1];
            if (!seen.add(f.getEntryPoint())) continue;
            if (f.getBody().getNumAddresses() > 0x4000) {   // skip huge shared helpers
                out.println("\n// ===== (skipped, large) " + f.getName() + " @ " + f.getEntryPoint());
                continue;
            }
            DecompileResults r = ifc.decompileFunction(f, 180, monitor);
            out.println("\n// ===== " + f.getName() + " @ " + f.getEntryPoint() + " depth " + depth);
            out.println(r.decompileCompleted() ? r.getDecompiledFunction().getC() : "// failed: " + r.getErrorMessage());
            out.flush();
            if (depth < maxDepth) {
                for (Function callee : f.getCalledFunctions(monitor)) {
                    queue.add(new Object[] {callee, depth + 1});
                }
            }
        }
        out.close();
    }
}
