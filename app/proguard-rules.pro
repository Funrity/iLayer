# JNI looks up native methods by name; renaming them would break the bridge.
-keepclasseswithmembernames class * {
    native <methods>;
}
-keep class com.ilayer.RuntimeBridge { *; }
