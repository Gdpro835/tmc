# ProGuard rules for the TMC Android port.
#
# Release builds keep minification off (see build.gradle). If minification is
# ever enabled, keep the JNI-bound native method names and the TmcNative class.

-keep class org.tmc.TmcNative { *; }
-keepclasseswithmembernames class * {
    native <methods>;
}

# The native library uses fixed-address sections; do not strip native symbols.
-keep class ** { *; }
