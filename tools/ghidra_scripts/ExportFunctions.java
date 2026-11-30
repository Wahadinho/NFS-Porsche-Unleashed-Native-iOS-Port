// Exports every function Ghidra found: entry, body size, name, calling convention, stack purge.
import ghidra.app.script.GhidraScript;
import ghidra.program.model.listing.*;
import java.io.*;
public class ExportFunctions extends GhidraScript {
    @Override public void run() throws Exception {
        String out = getScriptArgs().length > 0 ? getScriptArgs()[0] : "functions.tsv";
        try (PrintWriter w = new PrintWriter(new FileWriter(out))) {
            w.println("entry\tsize\tname\tcallconv\tpurge\tthunk");
            for (Function f : currentProgram.getFunctionManager().getFunctions(true)) {
                w.printf("%08x\t%d\t%s\t%s\t%d\t%b%n", f.getEntryPoint().getOffset(), f.getBody().getNumAddresses(),
                    f.getName(), f.getCallingConventionName(), f.getStackPurgeSize(), f.isThunk());
            }
        }
    }
}
