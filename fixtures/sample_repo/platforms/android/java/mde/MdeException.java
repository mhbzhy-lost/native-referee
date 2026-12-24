package mde;

/**
 * Host-facing failure of {@link MdeDynamicEngine}: carries the engine status code (a {@code mde_status_t}
 * value) plus a human-readable message. Raised for closed engines, rejected arguments and non-OK statuses.
 */
public final class MdeException extends Exception {

    private static final long serialVersionUID = 1L;

    /** Engine status codes mirroring {@code mde_status_t} in {@code include/mde/mde_c_api.h}. */
    public static final int OK = 0;
    public static final int INVALID_ARG = 1;
    public static final int MALFORMED_JSON = 2;
    public static final int INTERNAL = 3;
    public static final int NOT_READY = 4;
    public static final int NOT_FOUND = 5;
    public static final int TIMEOUT = 6;
    public static final int REENTRANT = 7;
    public static final int CANCELLED = 8;
    public static final int SUPERSEDED = 9;
    public static final int JS_EXCEPTION = 10;
    public static final int ENGINE_STOPPED = 11;
    public static final int HOST_BRIDGE = 12;

    private final int code;

    public MdeException(int code, String message) {
        super(message);
        this.code = code;
    }

    /** @return the {@code mde_status_t} value carried by this failure */
    public int code() {
        return code;
    }
}
