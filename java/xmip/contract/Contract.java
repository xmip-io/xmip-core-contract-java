package xmip.contract;

/**
 * A content contract in Java - an example of a module of one's own, which
 * ADR-0042 decision 3 makes an external module behind the C ABI, compiled by
 * its author. A JVM cannot export the C entrypoint itself, so the shim in
 * {@code shim/} does: it hosts a JVM through JNI in the process that loads it,
 * which ADR-0018 keeps out of Xmip's own processes unless configuration invites
 * it, and forwards the contract table to this class. Nothing here touches Xmip's
 * Rust or its C header; the shim is the only thing that does.
 *
 * <p>What it claims: well-formedness is bytes (ADR-0042 decision 1). A Java
 * contract with a real standard replaces {@link #validate} and nothing else.
 */
public final class Contract {
    private Contract() {}

    /**
     * Judge a whole stream against the bound descriptor.
     *
     * @param descriptor what the Location bound, empty when nothing
     * @param bytes the stream, read to its end
     * @return empty when the stream holds, else the message the diagnostic carries
     */
    public static String validate(String descriptor, byte[] bytes) {
        return "";
    }

    /**
     * What the bound contract already determines about a key, or null.
     */
    public static String implies(String descriptor, String key) {
        if ("descriptor".equals(key) && descriptor != null && !descriptor.isEmpty()) {
            return descriptor;
        }
        return null;
    }
}
