package org.ffubox.app

import android.view.Surface

/**
 * Kotlin JNI bridge into libffubox_core.so, libffubox_nt32.so, and libffubox_jni.so.
 */
object NativeBridge {
    init {
        System.loadLibrary("ffubox_core")
        System.loadLibrary("ffubox_nt32")
        System.loadLibrary("ffubox_jni")
    }

    external fun nativeConfigureLogger(logPath: String)
    external fun nativeDetectHost(): String
    external fun nativeGetLogTail(maxLines: Int): String
    external fun nativeClearLogs()
    external fun nativeRunGuestExe(
        profileDir: String,
        exeName: String,
        args: String,
        subsystem: Int,
        enableFastmem: Boolean
    ): String

    external fun nativeInspectFfu(ffuPath: String): String
    external fun nativeInspectFfuFd(fd: Int): String
    external fun nativeExtractFfuProfileFd(fd: Int, outProfileDir: String): String
    external fun nativeGetExtractProgress(): String
    external fun nativeCheckProfile(profileDir: String): String
    external fun nativeSetSurface(surface: Surface?)
    external fun nativeStartW10mShell(profileDir: String, enableFastmem: Boolean): String
    external fun nativeStopShell()
    external fun nativeGetShellFrameCount(): Int
    external fun nativeGetShellStats(): String
    external fun nativeCreateSession(profileDir: String): Long
    external fun nativeBootProfile(sessionHandle: Long): Int
}
