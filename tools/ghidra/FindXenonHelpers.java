// Finds the Xbox 360 CRT register save/restore helpers that XenonRecomp needs,
// labels them, creates functions there, and prints TOML lines for
// config/575207D2.toml.
//
// Install: Script Manager -> "Manage Script Directories" -> add tools/ghidra,
// then run FindXenonHelpers with default.xex open. Load it with an XEX loader
// extension (for example XEXLoaderWV), which picks a big-endian 64-bit PowerPC
// language with 32-bit addresses and maps the image at 0x82000000.
//@category Xbox360
//@author AcmeArsenalRecomp

import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.mem.Memory;
import ghidra.program.model.mem.MemoryBlock;
import ghidra.program.model.symbol.SourceType;

import java.util.ArrayList;
import java.util.List;

public class FindXenonHelpers extends GhidraScript {

    // key, label, pattern (first two instructions, big-endian) - the second
    // word rules out ordinary prologues that happen to start the same way.
    private static final Object[][] HELPERS = {
        { "restgprlr_14_address", "__restgprlr_14", new int[] { 0xE9C1FF68, 0xE9E1FF70 } }, // ld r14,-0x98(r1); ld r15,-0x90(r1)
        { "savegprlr_14_address", "__savegprlr_14", new int[] { 0xF9C1FF68, 0xF9E1FF70 } }, // std r14,-0x98(r1); std r15,-0x90(r1)
        { "restfpr_14_address",   "__restfpr_14",   new int[] { 0xC9CCFF70, 0xC9ECFF78 } }, // lfd f14,-0x90(r12); lfd f15,-0x88(r12)
        { "savefpr_14_address",   "__savefpr_14",   new int[] { 0xD9CCFF70, 0xD9ECFF78 } }, // stfd f14,-0x90(r12); stfd f15,-0x88(r12)
        { "restvmx_14_address",   "__restvmx_14",   new int[] { 0x3960FEE0, 0x7DCB60CE } }, // li r11,-0x120; lvx v14,r11,r12
        { "savevmx_14_address",   "__savevmx_14",   new int[] { 0x3960FEE0, 0x7DCB61CE } }, // li r11,-0x120; stvx v14,r11,r12
        { "restvmx_64_address",   "__restvmx_64",   new int[] { 0x3960FC00, 0x100B60CB } }, // li r11,-0x400; lvx128 v64,r11,r12
        { "savevmx_64_address",   "__savevmx_64",   new int[] { 0x3960FC00, 0x100B61CB } }, // li r11,-0x400; stvx128 v64,r11,r12
    };

    @Override
    protected void run() throws Exception {
        Memory memory = currentProgram.getMemory();
        StringBuilder toml = new StringBuilder();
        int resolved = 0;

        for (Object[] helper : HELPERS) {
            String key = (String) helper[0];
            String label = (String) helper[1];
            byte[] pattern = toBytes((int[]) helper[2]);

            List<Address> hits = new ArrayList<>();
            for (MemoryBlock block : memory.getBlocks()) {
                if (!block.isExecute() || !block.isInitialized()) {
                    continue;
                }
                Address cursor = block.getStart();
                while (cursor != null && cursor.compareTo(block.getEnd()) < 0 && !monitor.isCancelled()) {
                    Address hit = memory.findBytes(cursor, block.getEnd(), pattern, null, true, monitor);
                    if (hit == null) {
                        break;
                    }
                    if ((hit.getOffset() & 3) == 0) {
                        hits.add(hit);
                    }
                    cursor = hit.add(4);
                }
            }

            if (hits.size() == 1) {
                Address a = hits.get(0);
                createLabel(a, label, true, SourceType.USER_DEFINED);
                disassemble(a);
                if (getFunctionAt(a) == null) {
                    createFunction(a, label);
                }
                toml.append(String.format("%s = 0x%08X%n", key, a.getOffset()));
                resolved++;
            } else if (hits.isEmpty()) {
                toml.append(String.format("# %s = NOT FOUND (search manually, docs/CHECKLIST.md 1.3)%n", key));
            } else {
                toml.append(String.format("# %s = AMBIGUOUS:", key));
                for (Address a : hits) {
                    toml.append(String.format(" 0x%08X", a.getOffset()));
                }
                toml.append(System.lineSeparator());
            }
        }

        println("---- paste into config/575207D2.toml ----");
        println(toml.toString());
        println(String.format("%d/%d helpers resolved", resolved, HELPERS.length));
    }

    private static byte[] toBytes(int[] words) {
        byte[] out = new byte[words.length * 4];
        for (int i = 0; i < words.length; i++) {
            out[i * 4]     = (byte) (words[i] >>> 24);
            out[i * 4 + 1] = (byte) (words[i] >>> 16);
            out[i * 4 + 2] = (byte) (words[i] >>> 8);
            out[i * 4 + 3] = (byte) words[i];
        }
        return out;
    }
}
