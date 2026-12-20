# JNI entry points and callback interfaces are looked up by name.
-keep class com.weenas.cadb.CadbNative { *; }
-keep class com.weenas.cadb.NativeEntry { *; }
-keep interface com.weenas.cadb.NativeProgress { *; }
-keep interface com.weenas.cadb.CadbAuthProvider { *; }
