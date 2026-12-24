package mde;

/**
 * JNI bridge for the engine's envelope echo (Spec §2.2). The declaration is the single source of truth for
 * {@code Java_mde_NativeBridge_envelopeEcho} in {@code adapters/android/mde_android_jni.cpp}.
 */
public final class NativeBridge {

    private NativeBridge() {}

    /**
     * Echoes a JSON envelope through the native layer.
     *
     * @param requestJson UTF-16 Java string; the adapter converts it to modified-UTF-8-free UTF-8
     * @param outStatus    when non-empty, receives the {@code mde_status_t} of the call in {@code outStatus[0]}
     * @return the echoed envelope, or {@code null} when the call did not produce a response
     */
    public static native String envelopeEcho(String requestJson, int[] outStatus);
}
