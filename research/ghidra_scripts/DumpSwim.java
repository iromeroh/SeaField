// Decompile the code behind Starfield's swimming/floating character states and swim settings.
// Headless: -postScript DumpSwim.java <out.txt> <depth>
//   strings  : every function that references one of STRINGS is decompiled
//   classes  : every virtual function of each class in CLASSES (vtable found through RTTI) is decompiled
// @category PlayerDiving
import ghidra.app.decompiler.DecompInterface;
import ghidra.app.decompiler.DecompileResults;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import ghidra.program.model.mem.Memory;
import ghidra.program.model.symbol.Reference;

import java.io.PrintWriter;
import java.nio.charset.StandardCharsets;
import java.util.LinkedHashMap;
import java.util.Map;

public class DumpSwim extends GhidraScript {
    static final String[] STRINGS = {
        "fPlayerWaterSurface:Havok", "bDownFloat:Havok", "fDownFloatSpeed:Havok", "bUpFloat:Havok",
        "fUpFloatSpeed:Havok", "fNeckUnderwaterThreshold", "fShouldersUnderwaterThreshold",
        "fShouldersUnderwaterExitThreshold", "fActorSwimBreathTime", "fActorSwimBreathDamage",
        "fActorLeaveWaterBreathTimer", "fSubmergedMaxSpeed", "IsCameraUnderWater", "OnPlayerSwimming",
    };
    static final String[] CLASSES = {
        ".?AVbhkCharacterStateSwimming@@", ".?AVbhkCharacterStateFloating@@",
    };

    DecompInterface ifc;
    PrintWriter out;
    Map<Address, String> done = new LinkedHashMap<>();

    Address findString(String s) throws Exception {
        byte[] bytes = (s + "\0").getBytes(StandardCharsets.US_ASCII);
        Memory mem = currentProgram.getMemory();
        Address a = mem.findBytes(currentProgram.getMinAddress(), bytes, null, true, monitor);
        while (a != null) {
            byte prev = mem.getByte(a.subtract(1));
            if (prev == 0) return a;
            a = mem.findBytes(a.add(1), bytes, null, true, monitor);
        }
        return null;
    }

    void decompile(Function f, String why) {
        if (f == null || done.containsKey(f.getEntryPoint())) {
            if (f != null) out.println("// (already dumped) " + f.getName() + " @ " + f.getEntryPoint() + " <- " + why);
            return;
        }
        done.put(f.getEntryPoint(), why);
        DecompileResults r = ifc.decompileFunction(f, 120, monitor);
        out.println("\n// ===== " + f.getName() + " @ " + f.getEntryPoint() + "  rva=0x"
            + Long.toHexString(f.getEntryPoint().subtract(currentProgram.getImageBase())) + "  <- " + why);
        out.println(r.decompileCompleted() ? r.getDecompiledFunction().getC() : "// decompile failed: " + r.getErrorMessage());
        out.flush();
    }

    @Override
    protected void run() throws Exception {
        String[] args = getScriptArgs();
        out = new PrintWriter(args[0], StandardCharsets.UTF_8);
        ifc = new DecompInterface();
        ifc.openProgram(currentProgram);
        Memory mem = currentProgram.getMemory();
        Address base = currentProgram.getImageBase();

        for (String s : STRINGS) {
            Address a = findString(s);
            out.println("\n// ##### string " + s + " @ " + a);
            if (a == null) continue;
            for (Reference ref : getReferencesTo(a)) {
                Function f = getFunctionContaining(ref.getFromAddress());
                out.println("//   ref from " + ref.getFromAddress() + " in " + (f == null ? "?" : f.getName()));
                decompile(f, "string " + s);
            }
        }

        for (String cls : CLASSES) {
            Address name = findString(cls);
            out.println("\n// ##### class " + cls + " name @ " + name);
            if (name == null) continue;
            Address td = name.subtract(0x10);
            int tdRva = (int) td.subtract(base);
            // CompleteObjectLocator: sig(4)=1, offset(4)=0, cdOffset(4), pTypeDescriptor RVA(4), ...
            byte[] pat = new byte[] {(byte) tdRva, (byte) (tdRva >> 8), (byte) (tdRva >> 16), (byte) (tdRva >> 24)};
            Address hit = mem.findBytes(currentProgram.getMinAddress(), pat, null, true, monitor);
            while (hit != null) {
                Address col = hit.subtract(12);
                if (mem.getInt(col) == 1 && mem.getInt(col.add(4)) == 0) {
                    byte[] colPtr = new byte[8];
                    long colVa = col.getOffset();
                    for (int i = 0; i < 8; i++) colPtr[i] = (byte) (colVa >> (8 * i));
                    Address vp = mem.findBytes(currentProgram.getMinAddress(), colPtr, null, true, monitor);
                    while (vp != null) {
                        Address vt = vp.add(8);
                        out.println("//   vtable @ " + vt + " rva=0x" + Long.toHexString(vt.subtract(base)));
                        for (int i = 0; i < 40; i++) {
                            long fva = mem.getLong(vt.add(8L * i));
                            Address fa = toAddr(fva);
                            Function f = getFunctionAt(fa);
                            if (f == null && mem.getBlock(fa) != null && mem.getBlock(fa).isExecute()) {
                                f = createFunction(fa, null);
                            }
                            if (f == null) break;
                            decompile(f, cls + " vfunc " + i);
                        }
                        vp = mem.findBytes(vp.add(1), colPtr, null, true, monitor);
                    }
                }
                hit = mem.findBytes(hit.add(1), pat, null, true, monitor);
            }
        }
        out.close();
    }
}
