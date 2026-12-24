# The JNI entry points are resolved by name at runtime; never strip or rename them.
-keepclasseswithmembernames class * {
    native <methods>;
}
