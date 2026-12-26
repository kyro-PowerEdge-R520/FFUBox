package org.ffubox.app

/**
 * Kotlin JNI bridge into libffubox_core.so (and dynamically loaded personality kernels).
 */
object NativeBridge {
    init {
        System.loadLibrary("ffubox_core")
    }

    external fun nativeDetectHost(): String
    external fun nativeCreateSession(profileDir: String): Long
    external fun nativeBootProfile(sessionHandle: Long): Int
}
