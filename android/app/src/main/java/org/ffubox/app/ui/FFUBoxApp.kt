package org.ffubox.app.ui

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.graphics.SurfaceTexture
import android.net.Uri
import android.view.Surface
import android.view.TextureView
import android.widget.Toast
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.safeDrawingPadding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.systemBarsPadding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.Switch
import androidx.compose.material3.SwitchDefaults
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableLongStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.RectangleShape
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.viewinterop.AndroidView
import androidx.compose.ui.window.Dialog
import androidx.compose.ui.window.DialogProperties
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.ffubox.app.FfuInspectResult
import org.ffubox.app.GuestRunResult
import org.ffubox.app.HostInfo
import org.ffubox.app.InstalledPackage
import org.ffubox.app.NativeBridge
import org.ffubox.app.PackageInstaller
import org.ffubox.app.StoreRepository
import org.json.JSONObject
import java.io.File

private enum class AppScreen {
    Setup,
    Home,
    Settings,
    Store
}

private data class ProfileCheckState(
    val ready: Boolean = false,
    val hasNtdll: Boolean = false,
    val hasApiSet: Boolean = false,
    val hasStartHost: Boolean = false,
    val hasFltMc: Boolean = false,
    val hasBootPrep: Boolean = false,
    val startHostPath: String = ""
)

private val DEFAULT_REPOS = listOf(
    StoreRepository(
        name = "W10M Community Archive (JSON)",
        url = "https://ffubox.org/repos/w10m-10586-catalog.json",
        description = "Placeholder feed for verified ARMNT .appx / .appxbundle packages."
    ),
    StoreRepository(
        name = "Lumia Legacy XAP Index",
        url = "https://ffubox.org/repos/wp8-xap-catalog.json",
        description = "Placeholder feed for Silverlight / WP8.x .xap homebrew."
    )
)

private fun checkProfileNative(dir: File): ProfileCheckState {
    if (!dir.exists()) return ProfileCheckState()
    return runCatching {
        val raw = NativeBridge.nativeCheckProfile(dir.absolutePath)
        val jo = JSONObject(raw)
        ProfileCheckState(
            ready = jo.optBoolean("ready", false),
            hasNtdll = jo.optBoolean("hasNtdll", false),
            hasApiSet = jo.optBoolean("hasApiSet", false),
            hasStartHost = jo.optBoolean("hasStartHost", false),
            hasFltMc = jo.optBoolean("hasFltMc", false),
            hasBootPrep = jo.optBoolean("hasBootPrep", false),
            startHostPath = jo.optString("startHostPath", "")
        )
    }.getOrDefault(ProfileCheckState())
}

private fun findBestProfileDir(context: Context): Pair<File, ProfileCheckState> {
    val defaultDir = File(context.filesDir, "profiles/rm1085_10586")
    val roots = listOfNotNull(
        File(context.filesDir, "profiles"),
        context.getExternalFilesDir(null)?.let { File(it, "profiles") }
    )
    var firstPartial: Pair<File, ProfileCheckState>? = null
    for (root in roots) {
        val children = root.listFiles()
            ?.filter { it.isDirectory }
            ?.sortedByDescending { it.lastModified() }
            ?: continue
        for (dir in children) {
            val check = checkProfileNative(dir)
            if (check.ready) {
                return dir to check
            }
            if (check.hasNtdll && firstPartial == null) {
                firstPartial = dir to check
            }
        }
    }
    return firstPartial ?: (defaultDir to ProfileCheckState())
}

private fun formatProfileTitle(dir: File): String {
    val manifest = File(dir, "profile.json")
    if (manifest.exists()) {
        runCatching {
            val jo = JSONObject(manifest.readText())
            var id = jo.optString("id", "").ifBlank { jo.optString("profile_id", "") }
            val osBuild = jo.optString("os_build", "")
            val buildNum = Regex("""\b(10\d{3}|14\d{3}|15\d{3})\b""").find(osBuild)?.value
                ?: osBuild.split('.').getOrNull(2)?.takeIf { it.all(Char::isDigit) }
                ?: ""
            if (id.equals("RM-1085", ignoreCase = true) && !dir.name.contains("rm1085", ignoreCase = true)) {
                id = dir.name.replace('_', ' ').uppercase()
            }
            if (id.isNotBlank()) {
                return if (buildNum.isNotBlank()) "$id · Windows 10 Mobile $buildNum"
                else "$id · Windows 10 Mobile"
            }
        }
    }
    val raw = dir.name.replace('_', ' ').uppercase()
    return "$raw · Windows 10 Mobile"
}

private fun sanitizeProfileName(platformId: String, osVersion: String): String {
    val base = platformId
        .lowercase()
        .replace(Regex("[^a-z0-9]+"), "_")
        .trim('_')
        .ifBlank { "w10m" }
    val ver = osVersion.split('.').getOrNull(2)?.filter { it.isDigit() }.orEmpty()
    return if (ver.isNotBlank()) "${base}_${ver}" else base
}

@Composable
fun FFUBoxApp() {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val logFile = remember { File(context.filesDir, "logs/ffubox.log") }

    var initialized by remember { mutableStateOf(false) }
    var currentScreen by remember { mutableStateOf(AppScreen.Setup) }
    var profileDir by remember { mutableStateOf(File(context.filesDir, "profiles/rm1085_10586")) }
    var profileCheck by remember { mutableStateOf(ProfileCheckState()) }
    var profileDisplayName by remember { mutableStateOf("Windows 10 Mobile") }

    var hostInfo by remember { mutableStateOf(HostInfo()) }
    var enableFastmem by remember { mutableStateOf(true) }
    var showW10mShell by remember { mutableStateOf(false) }
    var isRunningGuest by remember { mutableStateOf(false) }
    var runningLabel by remember { mutableStateOf("") }
    var consoleResult by remember { mutableStateOf<GuestRunResult?>(null) }

    // Inline FFU setup state
    var isSettingUpFfu by remember { mutableStateOf(false) }
    var setupDeviceLabel by remember { mutableStateOf<String?>(null) }
    var setupStatusText by remember { mutableStateOf<String?>(null) }
    var setupErrorText by remember { mutableStateOf<String?>(null) }
    var setupFilesDone by remember { mutableLongStateOf(0L) }
    var setupBytesDone by remember { mutableLongStateOf(0L) }

    var installedPackages by remember { mutableStateOf<List<InstalledPackage>>(emptyList()) }
    var sideloadStatus by remember { mutableStateOf<String?>(null) }
    var logTail by remember { mutableStateOf("") }

    fun refreshProfileState(dirOverride: File? = null, navigateIfReady: Boolean = false) {
        val (active, check) = if (dirOverride != null) {
            dirOverride to checkProfileNative(dirOverride)
        } else {
            findBestProfileDir(context)
        }
        profileDir = active
        profileCheck = check
        profileDisplayName = formatProfileTitle(active)
        installedPackages = PackageInstaller.loadInstalled(active)
        if (navigateIfReady && check.ready) {
            currentScreen = AppScreen.Home
        } else if (!check.ready && currentScreen == AppScreen.Home) {
            currentScreen = AppScreen.Setup
        }
    }

    fun refreshLogs() {
        logTail = runCatching { NativeBridge.nativeGetLogTail(150) }.getOrDefault("")
    }

    LaunchedEffect(Unit) {
        withContext(Dispatchers.IO) {
            runCatching {
                NativeBridge.nativeConfigureLogger(logFile.absolutePath)
                val raw = NativeBridge.nativeDetectHost()
                hostInfo = HostInfo.parse(raw)
                refreshLogs()
            }.onFailure { err ->
                hostInfo = HostInfo(tier = "JNI Load Error: ${err.message}")
            }
            val (active, check) = findBestProfileDir(context)
            val display = formatProfileTitle(active)
            val pkgs = PackageInstaller.loadInstalled(active)
            withContext(Dispatchers.Main) {
                profileDir = active
                profileCheck = check
                profileDisplayName = display
                installedPackages = pkgs
                currentScreen = if (check.ready) AppScreen.Home else AppScreen.Setup
                initialized = true
            }
        }
    }

    val ffuPicker = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.OpenDocument()
    ) { uri: Uri? ->
        if (uri == null || isSettingUpFfu) return@rememberLauncherForActivityResult
        currentScreen = AppScreen.Setup
        isSettingUpFfu = true
        setupErrorText = null
        setupDeviceLabel = null
        setupStatusText = "Inspecting firmware image..."
        setupFilesDone = 0L
        setupBytesDone = 0L

        scope.launch(Dispatchers.IO) {
            // Step 1: Inspect FFU header
            val inspectRes = try {
                context.contentResolver.openFileDescriptor(uri, "r")?.use { pfd ->
                    val json = NativeBridge.nativeInspectFfuFd(pfd.fd)
                    FfuInspectResult.fromJson(json)
                } ?: FfuInspectResult(ok = false, error = "Unable to open selected .ffu file")
            } catch (e: Exception) {
                FfuInspectResult(ok = false, error = e.message ?: "Failed to inspect .ffu")
            }

            if (!inspectRes.ok) {
                withContext(Dispatchers.Main) {
                    isSettingUpFfu = false
                    setupErrorText = inspectRes.error
                    setupStatusText = null
                    refreshLogs()
                }
                return@launch
            }

            val hasMainOs = inspectRes.partitions.any { it.name.equals("MainOS", ignoreCase = true) }
            if (!hasMainOs) {
                withContext(Dispatchers.Main) {
                    isSettingUpFfu = false
                    setupErrorText = "Selected FFU does not contain a MainOS partition."
                    setupStatusText = null
                    refreshLogs()
                }
                return@launch
            }

            val deviceLabel = buildString {
                append(inspectRes.platformId.ifBlank { "Windows 10 Mobile" })
                if (inspectRes.osVersion.isNotBlank()) {
                    append(" · ")
                    append(inspectRes.osVersion)
                }
            }
            val targetName = sanitizeProfileName(inspectRes.platformId, inspectRes.osVersion)
            val targetDir = File(context.filesDir, "profiles/$targetName")

            withContext(Dispatchers.Main) {
                setupDeviceLabel = deviceLabel
                setupStatusText = "Extracting MainOS system files..."
            }

            // Step 2: Poll extraction progress while nativeExtractFfuProfileFd runs
            val poller = launch {
                while (isSettingUpFfu) {
                    val prog = runCatching { NativeBridge.nativeGetExtractProgress() }.getOrDefault("0|0")
                    val parts = prog.split('|')
                    val files = parts.getOrNull(0)?.toLongOrNull() ?: 0L
                    val bytes = parts.getOrNull(1)?.toLongOrNull() ?: 0L
                    withContext(Dispatchers.Main) {
                        setupFilesDone = files
                        setupBytesDone = bytes
                    }
                    delay(250L)
                }
            }

            val resJson = try {
                context.contentResolver.openFileDescriptor(uri, "r")?.use { pfd ->
                    NativeBridge.nativeExtractFfuProfileFd(pfd.fd, targetDir.absolutePath)
                } ?: """{"ok":false,"error":"Unable to reopen FFU file descriptor"}"""
            } catch (e: Exception) {
                """{"ok":false,"error":"${e.message?.replace("\"", "'") ?: "Extraction failed"}"}"""
            }

            isSettingUpFfu = false
            poller.cancel()

            val jo = runCatching { JSONObject(resJson) }.getOrNull()
            val ok = jo?.optBoolean("ok", false) ?: false
            val filesExtracted = jo?.optLong("filesExtracted", 0L) ?: 0L
            val bytesWritten = jo?.optLong("bytesWritten", 0L) ?: 0L

            withContext(Dispatchers.Main) {
                setupFilesDone = filesExtracted
                setupBytesDone = bytesWritten
                if (ok) {
                    refreshProfileState(targetDir, navigateIfReady = true)
                    if (profileCheck.ready) {
                        setupStatusText = null
                        setupErrorText = null
                        Toast.makeText(context, "$deviceLabel is ready!", Toast.LENGTH_SHORT).show()
                    } else {
                        setupStatusText = null
                        setupErrorText = buildString {
                            append("Extracted $filesExtracted files, but required shell binaries are missing: ")
                            val missing = mutableListOf<String>()
                            if (!profileCheck.hasNtdll) missing += "ntdll.dll"
                            if (!profileCheck.hasApiSet) missing += "ApiSetSchema.dll"
                            if (!profileCheck.hasStartHost) missing += "StartHost.exe"
                            append(missing.joinToString(", "))
                        }
                    }
                } else {
                    setupStatusText = null
                    setupErrorText = jo?.optString("error", resJson) ?: resJson
                }
                refreshLogs()
            }
        }
    }

    val packagePicker = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.OpenDocument()
    ) { uri: Uri? ->
        if (uri == null) return@rememberLauncherForActivityResult
        sideloadStatus = "Extracting package manifest..."
        scope.launch(Dispatchers.IO) {
            val res = PackageInstaller.sideloadFromUri(context, uri, profileDir)
            withContext(Dispatchers.Main) {
                res.onSuccess { pkg ->
                    installedPackages = PackageInstaller.loadInstalled(profileDir)
                    sideloadStatus = "Installed: ${pkg.displayName} (${pkg.version}) → ${pkg.packageFamilyName}"
                }.onFailure { err ->
                    sideloadStatus = "Sideload failed: ${err.message}"
                }
            }
        }
    }

    fun launchGuestExe(exeName: String, args: String, subsystem: Int) {
        if (isRunningGuest) return
        isRunningGuest = true
        runningLabel = exeName
        scope.launch(Dispatchers.IO) {
            val json = runCatching {
                NativeBridge.nativeRunGuestExe(
                    profileDir = profileDir.absolutePath,
                    exeName = exeName,
                    args = args,
                    subsystem = subsystem,
                    enableFastmem = enableFastmem
                )
            }.getOrElse { err ->
                """{"ok":false,"terminated":false,"exitCode":-1,"hitUnimpl":false,"stdout":"","lastError":"${err.message}","logs":[]}"""
            }
            val parsed = GuestRunResult.fromJson(exeName, args, json)
            withContext(Dispatchers.Main) {
                isRunningGuest = false
                runningLabel = ""
                consoleResult = parsed
                refreshLogs()
            }
        }
    }

    Box(
        modifier = Modifier
            .fillMaxSize()
            .background(MetroColors.Background)
            .safeDrawingPadding()
    ) {
        if (!initialized) {
            Box(modifier = Modifier.fillMaxSize(), contentAlignment = Alignment.Center) {
                CircularProgressIndicator(color = MetroColors.Accent, strokeWidth = 2.dp)
            }
        } else {
            when (currentScreen) {
                AppScreen.Setup -> SetupScreen(
                    isSettingUp = isSettingUpFfu,
                    deviceLabel = setupDeviceLabel,
                    statusText = setupStatusText,
                    errorText = setupErrorText,
                    filesDone = setupFilesDone,
                    bytesDone = setupBytesDone,
                    canCancelToHome = profileCheck.ready && !isSettingUpFfu,
                    onSelectFfu = { ffuPicker.launch(arrayOf("*/*")) },
                    onBackToHome = { currentScreen = AppScreen.Home }
                )

                AppScreen.Home -> HomeScreen(
                    profileDisplayName = profileDisplayName,
                    profileDir = profileDir,
                    onStart = { showW10mShell = true },
                    onOpenSettings = {
                        refreshLogs()
                        currentScreen = AppScreen.Settings
                    },
                    onOpenStore = { currentScreen = AppScreen.Store },
                    onChangeFfu = {
                        setupErrorText = null
                        setupStatusText = null
                        currentScreen = AppScreen.Setup
                    }
                )

                AppScreen.Settings -> SettingsScreen(
                    hostInfo = hostInfo,
                    profileDir = profileDir,
                    profileDisplayName = profileDisplayName,
                    profileCheck = profileCheck,
                    enableFastmem = enableFastmem,
                    isRunningGuest = isRunningGuest,
                    runningLabel = runningLabel,
                    logTail = logTail,
                    onBack = { currentScreen = if (profileCheck.ready) AppScreen.Home else AppScreen.Setup },
                    onToggleFastmem = { enableFastmem = it },
                    onRunFltMc = { launchGuestExe("fltMC.exe", "/?", subsystem = 3) },
                    onRunBootPrep = { launchGuestExe("BootPrep.exe", "", subsystem = 2) },
                    onImportFfu = {
                        setupErrorText = null
                        setupStatusText = null
                        currentScreen = AppScreen.Setup
                    },
                    onDeleteProfile = {
                        scope.launch(Dispatchers.IO) {
                            profileDir.deleteRecursively()
                            withContext(Dispatchers.Main) {
                                Toast.makeText(context, "Profile deleted", Toast.LENGTH_SHORT).show()
                                refreshProfileState()
                                currentScreen = if (profileCheck.ready) AppScreen.Home else AppScreen.Setup
                            }
                        }
                    },
                    onOpenStore = { currentScreen = AppScreen.Store },
                    onRefreshLogs = { refreshLogs() },
                    onClearLogs = {
                        runCatching { NativeBridge.nativeClearLogs() }
                        refreshLogs()
                    },
                    onCopyLogs = {
                        val cm = context.getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
                        cm.setPrimaryClip(ClipData.newPlainText("FFUBox Logs", logTail))
                        Toast.makeText(context, "Diagnostic log copied", Toast.LENGTH_SHORT).show()
                    }
                )

                AppScreen.Store -> StoreScreen(
                    installedPackages = installedPackages,
                    sideloadStatus = sideloadStatus,
                    repositories = DEFAULT_REPOS,
                    onBack = { currentScreen = if (profileCheck.ready) AppScreen.Home else AppScreen.Setup },
                    onSideload = { packagePicker.launch(arrayOf("*/*")) }
                )
            }
        }
    }

    // Console Output Dialog
    consoleResult?.let { result ->
        ConsoleOutputDialog(
            result = result,
            onDismiss = { consoleResult = null },
            onCopyStdout = {
                val cm = context.getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
                val text = buildString {
                    appendLine("${result.exeName} ${result.args}".trim())
                    appendLine("ok=${result.ok} terminated=${result.terminated} exitCode=${result.exitCode} hitUnimpl=${result.hitUnimpl}")
                    if (result.stdout.isNotBlank()) appendLine("\n--- STDOUT ---\n${result.stdout}")
                    if (result.lastError.isNotBlank()) appendLine("\n--- ERROR ---\n${result.lastError}")
                }
                cm.setPrimaryClip(ClipData.newPlainText("FFUBox Console Output", text))
                Toast.makeText(context, "Console output copied", Toast.LENGTH_SHORT).show()
            }
        )
    }

    // Live W10M Shell (StartHost.exe) SurfaceView Dialog
    if (showW10mShell) {
        W10mShellDialog(
            profileDir = profileDir,
            enableFastmem = enableFastmem,
            onDismiss = {
                showW10mShell = false
                refreshLogs()
            }
        )
    }
}

@Composable
private fun SetupScreen(
    isSettingUp: Boolean,
    deviceLabel: String?,
    statusText: String?,
    errorText: String?,
    filesDone: Long,
    bytesDone: Long,
    canCancelToHome: Boolean,
    onSelectFfu: () -> Unit,
    onBackToHome: () -> Unit
) {
    Column(
        modifier = Modifier
            .fillMaxSize()
            .padding(horizontal = 28.dp, vertical = 24.dp),
        verticalArrangement = Arrangement.Center,
        horizontalAlignment = Alignment.CenterHorizontally
    ) {
        Text(
            text = "FFUBox",
            color = MetroColors.TextPrimary,
            fontSize = 42.sp,
            fontWeight = FontWeight.Light,
            letterSpacing = (-1).sp
        )
        Spacer(modifier = Modifier.height(10.dp))
        Text(
            text = "Select a Windows 10 Mobile .ffu firmware image to set up your virtual phone",
            style = MetroTypography.TileValue.copy(color = MetroColors.TextSecondary),
            textAlign = TextAlign.Center
        )

        Spacer(modifier = Modifier.height(36.dp))

        if (isSettingUp) {
            MetroTile(
                modifier = Modifier.fillMaxWidth(),
                background = MetroColors.Surface,
                borderColor = MetroColors.Accent
            ) {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(20.dp),
                    verticalArrangement = Arrangement.spacedBy(10.dp)
                ) {
                    if (!deviceLabel.isNullOrBlank()) {
                        Text(deviceLabel, style = MetroTypography.TileTitle)
                    }
                    Text(
                        text = statusText ?: "Setting up...",
                        style = MetroTypography.TileValue.copy(color = MetroColors.TextSecondary)
                    )
                    LinearProgressIndicator(
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(4.dp),
                        color = MetroColors.Accent,
                        trackColor = Color(0xFF222222)
                    )
                    if (filesDone > 0L) {
                        val mb = bytesDone / (1024L * 1024L)
                        val detail = if (mb > 0L) "$filesDone files · ${mb} MB" else "$filesDone files extracted"
                        Text(
                            text = detail,
                            style = MetroTypography.MonoLog.copy(color = MetroColors.Accent)
                        )
                    }
                }
            }
        } else {
            Box(
                modifier = Modifier
                    .fillMaxWidth()
                    .background(MetroColors.Accent, RectangleShape)
                    .clickable(onClick = onSelectFfu)
                    .padding(vertical = 18.dp),
                contentAlignment = Alignment.Center
            ) {
                Text(
                    text = "Select .ffu Firmware",
                    color = Color.White,
                    fontSize = 18.sp,
                    fontWeight = FontWeight.SemiBold
                )
            }

            if (!errorText.isNullOrBlank()) {
                Spacer(modifier = Modifier.height(18.dp))
                MetroTile(
                    modifier = Modifier.fillMaxWidth(),
                    background = Color(0xFF1A0A0A),
                    borderColor = MetroColors.Danger
                ) {
                    Text(
                        text = errorText,
                        style = MetroTypography.MonoLog.copy(color = MetroColors.Danger),
                        modifier = Modifier.padding(14.dp),
                        softWrap = true
                    )
                }
            }

            if (canCancelToHome) {
                Spacer(modifier = Modifier.height(20.dp))
                MetroActionChip(label = "back to home", onClick = onBackToHome)
            }
        }
    }
}

@Composable
private fun HomeScreen(
    profileDisplayName: String,
    profileDir: File,
    onStart: () -> Unit,
    onOpenSettings: () -> Unit,
    onOpenStore: () -> Unit,
    onChangeFfu: () -> Unit
) {
    Column(
        modifier = Modifier
            .fillMaxSize()
            .padding(horizontal = 24.dp, vertical = 20.dp),
        verticalArrangement = Arrangement.SpaceBetween
    ) {
        // Top header
        Column {
            Text(text = "FFUBOX", style = MetroTypography.AppKicker)
            Spacer(modifier = Modifier.height(4.dp))
            Text(
                text = "home",
                style = MetroTypography.PivotActive
            )
        }

        // Center card + primary Start button
        Column(
            modifier = Modifier.fillMaxWidth(),
            verticalArrangement = Arrangement.spacedBy(16.dp)
        ) {
            MetroTile(
                modifier = Modifier.fillMaxWidth(),
                background = MetroColors.Surface,
                borderColor = MetroColors.TileBorder
            ) {
                Column(modifier = Modifier.padding(20.dp)) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.SpaceBetween,
                        verticalAlignment = Alignment.CenterVertically
                    ) {
                        Text("VIRTUAL PHONE", style = MetroTypography.TileCaption)
                        Text(
                            text = "READY",
                            color = Color(0xFF7CFC00),
                            fontSize = 11.sp,
                            fontWeight = FontWeight.Bold
                        )
                    }
                    Spacer(modifier = Modifier.height(8.dp))
                    Text(
                        text = profileDisplayName,
                        style = MetroTypography.TileTitle
                    )
                    Spacer(modifier = Modifier.height(4.dp))
                    Text(
                        text = profileDir.name,
                        style = MetroTypography.MonoLog.copy(color = MetroColors.TextSecondary)
                    )
                }
            }

            Box(
                modifier = Modifier
                    .fillMaxWidth()
                    .background(MetroColors.Accent, RectangleShape)
                    .clickable(onClick = onStart)
                    .padding(vertical = 20.dp),
                contentAlignment = Alignment.Center
            ) {
                Text(
                    text = "Start",
                    color = Color.White,
                    fontSize = 22.sp,
                    fontWeight = FontWeight.SemiBold
                )
            }
        }

        // Bottom secondary compact actions
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(bottom = 8.dp),
            horizontalArrangement = Arrangement.spacedBy(10.dp)
        ) {
            MetroActionChip(label = "settings", onClick = onOpenSettings)
            MetroActionChip(label = "store", onClick = onOpenStore)
            MetroActionChip(label = "change .ffu", onClick = onChangeFfu)
        }
    }
}

@Composable
private fun SettingsScreen(
    hostInfo: HostInfo,
    profileDir: File,
    profileDisplayName: String,
    profileCheck: ProfileCheckState,
    enableFastmem: Boolean,
    isRunningGuest: Boolean,
    runningLabel: String,
    logTail: String,
    onBack: () -> Unit,
    onToggleFastmem: (Boolean) -> Unit,
    onRunFltMc: () -> Unit,
    onRunBootPrep: () -> Unit,
    onImportFfu: () -> Unit,
    onDeleteProfile: () -> Unit,
    onOpenStore: () -> Unit,
    onRefreshLogs: () -> Unit,
    onClearLogs: () -> Unit,
    onCopyLogs: () -> Unit
) {
    Column(
        modifier = Modifier
            .fillMaxSize()
            .verticalScroll(rememberScrollState())
            .padding(horizontal = 20.dp, vertical = 14.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp)
    ) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically
        ) {
            Text("settings & tools", style = MetroTypography.PivotActive)
            MetroActionChip(label = "back", onClick = onBack)
        }

        // JIT Engine info
        Text("jit engine", style = MetroTypography.SectionHeader)
        MetroTile(
            modifier = Modifier.fillMaxWidth(),
            background = MetroColors.Surface,
            borderColor = MetroColors.TileBorder
        ) {
            Column(modifier = Modifier.padding(14.dp), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                Text(
                    text = if (hostInfo.tier.contains("Dynarmic", ignoreCase = true))
                        "Dynarmic ARM32→ARM64 JIT"
                    else
                        hostInfo.tier,
                    style = MetroTypography.TileValue.copy(fontWeight = FontWeight.SemiBold)
                )
                Text(
                    text = "Arch: ${hostInfo.arch} · Page: ${hostInfo.hostPageSize}B · AArch32 EL0: ${hostInfo.aarch32El0}",
                    style = MetroTypography.TileCaption.copy(color = MetroColors.TextSecondary)
                )
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(top = 6.dp),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically
                ) {
                    Column(modifier = Modifier.weight(1f)) {
                        Text("Dynarmic fastmem", style = MetroTypography.TileValue)
                        Text(
                            "Direct 4GB arena offset addressing",
                            style = MetroTypography.TileCaption.copy(color = MetroColors.TextSecondary)
                        )
                    }
                    Switch(
                        checked = enableFastmem,
                        onCheckedChange = onToggleFastmem,
                        colors = SwitchDefaults.colors(
                            checkedThumbColor = Color.White,
                            checkedTrackColor = MetroColors.Accent,
                            uncheckedThumbColor = Color.White,
                            uncheckedTrackColor = Color(0xFF333333)
                        )
                    )
                }
            }
        }

        // Profile management
        Text("profile", style = MetroTypography.SectionHeader)
        MetroTile(
            modifier = Modifier.fillMaxWidth(),
            background = MetroColors.Surface,
            borderColor = MetroColors.TileBorder
        ) {
            Column(modifier = Modifier.padding(14.dp), verticalArrangement = Arrangement.spacedBy(8.dp)) {
                Text(profileDisplayName, style = MetroTypography.TileValue.copy(fontWeight = FontWeight.SemiBold))
                Text(
                    text = profileDir.absolutePath,
                    style = MetroTypography.MonoLog.copy(color = MetroColors.TextSecondary)
                )
                Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    MetroActionChip(label = "import .ffu", onClick = onImportFfu)
                    MetroActionChip(label = "store / sideload", onClick = onOpenStore)
                    MetroActionChip(label = "delete profile", onClick = onDeleteProfile)
                }
            }
        }

        // Developer CLI tools
        Text("developer tools", style = MetroTypography.SectionHeader)
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(10.dp)
        ) {
            MetroTile(
                modifier = Modifier
                    .weight(1f)
                    .clickable(enabled = !isRunningGuest && profileCheck.hasFltMc, onClick = onRunFltMc),
                background = MetroColors.Surface,
                borderColor = if (profileCheck.hasFltMc) MetroColors.Accent else MetroColors.TileBorder
            ) {
                Column(modifier = Modifier.padding(14.dp)) {
                    Text("fltMC.exe", style = MetroTypography.TileValue.copy(fontWeight = FontWeight.SemiBold))
                    Text(
                        text = if (isRunningGuest && runningLabel == "fltMC.exe") "running..."
                        else if (profileCheck.hasFltMc) "run /? (CUI)" else "not found",
                        style = MetroTypography.TileCaption.copy(color = MetroColors.TextSecondary)
                    )
                }
            }

            MetroTile(
                modifier = Modifier
                    .weight(1f)
                    .clickable(enabled = !isRunningGuest && profileCheck.hasBootPrep, onClick = onRunBootPrep),
                background = MetroColors.Surface,
                borderColor = if (profileCheck.hasBootPrep) MetroColors.Accent else MetroColors.TileBorder
            ) {
                Column(modifier = Modifier.padding(14.dp)) {
                    Text("BootPrep.exe", style = MetroTypography.TileValue.copy(fontWeight = FontWeight.SemiBold))
                    Text(
                        text = if (isRunningGuest && runningLabel == "BootPrep.exe") "running..."
                        else if (profileCheck.hasBootPrep) "run native NT" else "not found",
                        style = MetroTypography.TileCaption.copy(color = MetroColors.TextSecondary)
                    )
                }
            }
        }

        // Diagnostic logs
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically
        ) {
            Text("diagnostic log", style = MetroTypography.SectionHeader)
            Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                MetroActionChip(label = "refresh", onClick = onRefreshLogs)
                MetroActionChip(label = "copy", onClick = onCopyLogs)
                MetroActionChip(label = "clear", onClick = onClearLogs)
            }
        }

        Box(
            modifier = Modifier
                .fillMaxWidth()
                .height(220.dp)
                .background(Color(0xFF0A0A0A))
                .border(BorderStroke(1.dp, MetroColors.TileBorder), RectangleShape)
                .verticalScroll(rememberScrollState())
                .horizontalScroll(rememberScrollState())
                .padding(10.dp)
        ) {
            Text(
                text = logTail.ifBlank { "(log buffer empty)" },
                style = MetroTypography.MonoLog
            )
        }

        Spacer(modifier = Modifier.height(16.dp))
    }
}

@Composable
private fun StoreScreen(
    installedPackages: List<InstalledPackage>,
    sideloadStatus: String?,
    repositories: List<StoreRepository>,
    onBack: () -> Unit,
    onSideload: () -> Unit
) {
    Column(
        modifier = Modifier
            .fillMaxSize()
            .verticalScroll(rememberScrollState())
            .padding(horizontal = 20.dp, vertical = 14.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp)
    ) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically
        ) {
            Text("store & sideload", style = MetroTypography.PivotActive)
            MetroActionChip(label = "back", onClick = onBack)
        }

        MetroTile(
            modifier = Modifier
                .fillMaxWidth()
                .clickable(onClick = onSideload),
            background = MetroColors.Accent
        ) {
            Column(modifier = Modifier.padding(16.dp)) {
                Text("SIDELOAD .APPX / .XAP", style = MetroTypography.TileCaption)
                Spacer(modifier = Modifier.height(4.dp))
                Text("Install package from storage", style = MetroTypography.TileTitle)
                Spacer(modifier = Modifier.height(4.dp))
                Text(
                    text = "Extracts AppxManifest.xml and payload into overlay/Program Files/WindowsApps/",
                    style = MetroTypography.TileCaption
                )
            }
        }

        sideloadStatus?.let { status ->
            MetroTile(
                modifier = Modifier.fillMaxWidth(),
                background = MetroColors.Surface,
                borderColor = MetroColors.Accent
            ) {
                Text(
                    text = status,
                    style = MetroTypography.MonoLog,
                    modifier = Modifier.padding(12.dp)
                )
            }
        }

        Text("installed packages (${installedPackages.size})", style = MetroTypography.SectionHeader)
        if (installedPackages.isEmpty()) {
            MetroTile(
                modifier = Modifier.fillMaxWidth(),
                background = MetroColors.Surface,
                borderColor = MetroColors.TileBorder
            ) {
                Text(
                    text = "No sideloaded packages yet.",
                    style = MetroTypography.TileValue.copy(color = MetroColors.TextSecondary),
                    modifier = Modifier.padding(14.dp)
                )
            }
        } else {
            installedPackages.forEach { pkg ->
                MetroTile(
                    modifier = Modifier.fillMaxWidth(),
                    background = MetroColors.Surface,
                    borderColor = MetroColors.AccentMuted
                ) {
                    Column(modifier = Modifier.padding(14.dp)) {
                        Text(pkg.displayName, style = MetroTypography.TileTitle)
                        Text(
                            text = "${pkg.packageFamilyName}  •  v${pkg.version}  •  ${pkg.processorArchitecture}",
                            style = MetroTypography.TileCaption.copy(color = MetroColors.Accent)
                        )
                        Text(
                            text = "Executable: ${pkg.executable}",
                            style = MetroTypography.MonoLog
                        )
                    }
                }
            }
        }

        Text("repositories", style = MetroTypography.SectionHeader)
        repositories.forEach { repo ->
            MetroTile(
                modifier = Modifier.fillMaxWidth(),
                background = MetroColors.Surface,
                borderColor = MetroColors.TileBorder
            ) {
                Column(modifier = Modifier.padding(14.dp)) {
                    Text(repo.name, style = MetroTypography.TileValue.copy(fontWeight = FontWeight.SemiBold))
                    Text(repo.url, style = MetroTypography.MonoLog.copy(color = MetroColors.Accent))
                    Spacer(modifier = Modifier.height(2.dp))
                    Text(
                        repo.description,
                        style = MetroTypography.TileCaption.copy(color = MetroColors.TextSecondary)
                    )
                }
            }
        }

        Spacer(modifier = Modifier.height(20.dp))
    }
}

@Composable
private fun ConsoleOutputDialog(
    result: GuestRunResult,
    onDismiss: () -> Unit,
    onCopyStdout: () -> Unit
) {
    Dialog(
        onDismissRequest = onDismiss,
        properties = DialogProperties(usePlatformDefaultWidth = false, decorFitsSystemWindows = false)
    ) {
        Column(
            modifier = Modifier
                .fillMaxSize()
                .safeDrawingPadding()
                .padding(16.dp)
                .background(Color(0xFF050505))
                .border(BorderStroke(2.dp, MetroColors.Accent), RectangleShape)
                .padding(16.dp)
        ) {
            Text(
                text = "${result.exeName} ${result.args}".trim(),
                style = MetroTypography.TileTitle
            )
            Spacer(modifier = Modifier.height(6.dp))

            Row(horizontalArrangement = Arrangement.spacedBy(12.dp)) {
                Text(
                    text = if (result.ok && !result.hitUnimpl) "OK" else "FAILED",
                    color = if (result.ok && !result.hitUnimpl) Color(0xFF7CFC00) else MetroColors.Danger,
                    fontSize = 12.sp,
                    fontWeight = FontWeight.Bold
                )
                Text(
                    text = "exitCode=${result.exitCode}",
                    color = MetroColors.TextPrimary,
                    fontSize = 12.sp
                )
                Text(
                    text = "UNIMPL=${if (result.hitUnimpl) "YES" else "0"}",
                    color = if (result.hitUnimpl) MetroColors.Warning else Color(0xFF7CFC00),
                    fontSize = 12.sp,
                    fontWeight = FontWeight.Bold
                )
            }

            Spacer(modifier = Modifier.height(12.dp))
            Text("STDOUT", style = MetroTypography.SectionHeader)
            Spacer(modifier = Modifier.height(4.dp))

            Box(
                modifier = Modifier
                    .fillMaxWidth()
                    .weight(1f)
                    .background(Color.Black)
                    .border(BorderStroke(1.dp, MetroColors.TileBorder), RectangleShape)
                    .verticalScroll(rememberScrollState())
                    .padding(10.dp)
            ) {
                Text(
                    text = buildString {
                        if (result.stdout.isNotBlank()) {
                            append(result.stdout)
                        } else {
                            append("(no stdout emitted)")
                        }
                        if (result.lastError.isNotBlank()) {
                            append("\n\n--- LAST ERROR ---\n")
                            append(result.lastError)
                        }
                    },
                    style = MetroTypography.MonoLog,
                    softWrap = true
                )
            }

            Spacer(modifier = Modifier.height(12.dp))
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.End
            ) {
                MetroActionChip(label = "copy output", onClick = onCopyStdout)
                Spacer(modifier = Modifier.width(10.dp))
                MetroActionChip(label = "close", onClick = onDismiss)
            }
        }
    }
}

@Composable
private fun W10mShellDialog(
    profileDir: File,
    enableFastmem: Boolean,
    onDismiss: () -> Unit
) {
    val context = LocalContext.current
    var frameCount by remember { mutableIntStateOf(0) }
    var currentFps by remember { mutableIntStateOf(0) }
    var statusText by remember { mutableStateOf("Booting Windows 10 Mobile...") }
    var shellError by remember { mutableStateOf<String?>(null) }
    var showLogs by remember { mutableStateOf(false) }
    var liveLogs by remember { mutableStateOf("") }
    var copiedNotice by remember { mutableStateOf(false) }
    var activeSurface by remember { mutableStateOf<Surface?>(null) }

    DisposableEffect(Unit) {
        onDispose {
            runCatching { NativeBridge.nativeStopShell() }
            runCatching { NativeBridge.nativeSetSurface(null) }
            activeSurface?.release()
            activeSurface = null
        }
    }

    LaunchedEffect(profileDir, enableFastmem) {
        launch(Dispatchers.IO) {
            val raw = runCatching {
                NativeBridge.nativeStartW10mShell(profileDir.absolutePath, enableFastmem)
            }.getOrElse { err ->
                """{"ok":false,"frames":0,"lastError":"${err.message}","logs":[]}"""
            }
            val parsedErr = runCatching {
                val jo = JSONObject(raw)
                val ok = jo.optBoolean("ok", false)
                val err = jo.optString("lastError", "")
                val frames = jo.optInt("frames", 0)
                if (!ok && err.isNotBlank()) err else if (!ok && frames == 0) "Shell exited without presenting frames" else null
            }.getOrNull()
            withContext(Dispatchers.Main) {
                shellError = parsedErr
                statusText = if (parsedErr != null) "Stopped: $parsedErr" else "Shell stopped ($frameCount frames)"
                liveLogs = runCatching { NativeBridge.nativeGetLogTail(120) }.getOrDefault("")
            }
        }

        var prevFrames = 0
        var prevTimeMs = System.currentTimeMillis()
        while (true) {
            val statsRaw = runCatching { NativeBridge.nativeGetShellStats() }.getOrDefault("0|0|WAIT|0|0|0")
            val parts = statsRaw.split('|')
            val fc = parts.getOrNull(0)?.toIntOrNull() ?: 0
            val nz = parts.getOrNull(1)?.toLongOrNull() ?: 0L
            val blit = parts.getOrNull(2) ?: "WAIT"
            val draws = parts.getOrNull(5)?.toIntOrNull() ?: 0
            val nowMs = System.currentTimeMillis()
            val dtMs = (nowMs - prevTimeMs).coerceAtLeast(1L)
            if (dtMs >= 1000L) {
                currentFps = (((fc - prevFrames).coerceAtLeast(0) * 1000L) / dtMs).toInt()
                prevFrames = fc
                prevTimeMs = nowMs
            }
            frameCount = fc
            if (fc > 0 && shellError == null) {
                val nzStr = if (nz >= 1000L) "${nz / 1000L}k" else "$nz"
                statusText = "LIVE • $fc f ($currentFps fps) • draw=$draws • nz=$nzStr • blit=$blit"
            }
            if (showLogs) {
                liveLogs = withContext(Dispatchers.IO) {
                    runCatching { NativeBridge.nativeGetLogTail(100) }.getOrDefault("")
                }
            }
            delay(250L)
        }
    }

    Dialog(
        onDismissRequest = {
            runCatching { NativeBridge.nativeStopShell() }
            onDismiss()
        },
        properties = DialogProperties(usePlatformDefaultWidth = false, decorFitsSystemWindows = false)
    ) {
        Box(
            modifier = Modifier
                .fillMaxSize()
                .background(Color.Black)
                .systemBarsPadding()
        ) {
            AndroidView(
                modifier = Modifier
                    .align(Alignment.Center)
                    .fillMaxSize()
                    .aspectRatio(9f / 16f, matchHeightConstraintsFirst = true),
                factory = { ctx ->
                    TextureView(ctx).apply {
                        isOpaque = true
                        surfaceTextureListener = object : TextureView.SurfaceTextureListener {
                            override fun onSurfaceTextureAvailable(
                                surfaceTexture: SurfaceTexture,
                                width: Int,
                                height: Int
                            ) {
                                surfaceTexture.setDefaultBufferSize(1440, 2560)
                                activeSurface?.release()
                                val s = Surface(surfaceTexture)
                                activeSurface = s
                                runCatching { NativeBridge.nativeSetSurface(s) }
                            }

                            override fun onSurfaceTextureSizeChanged(
                                surfaceTexture: SurfaceTexture,
                                width: Int,
                                height: Int
                            ) {
                                // Geometry is driven by ANativeWindow_setBuffersGeometry(1440, 2560)
                            }

                            override fun onSurfaceTextureDestroyed(surfaceTexture: SurfaceTexture): Boolean {
                                runCatching { NativeBridge.nativeSetSurface(null) }
                                activeSurface?.release()
                                activeSurface = null
                                return true
                            }

                            override fun onSurfaceTextureUpdated(surfaceTexture: SurfaceTexture) {
                                // Frame presented
                            }
                        }
                    }
                }
            )

            Row(
                modifier = Modifier
                    .align(Alignment.TopCenter)
                    .fillMaxWidth()
                    .background(Color.Black.copy(alpha = 0.72f))
                    .padding(horizontal = 12.dp, vertical = 10.dp),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically
            ) {
                Text(
                    text = statusText,
                    style = MetroTypography.MonoLog.copy(
                        color = if (shellError != null) MetroColors.Warning else Color.White
                    ),
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    modifier = Modifier.weight(1f)
                )
                Spacer(modifier = Modifier.width(8.dp))
                MetroActionChip(
                    label = if (copiedNotice) "copied" else "copy",
                    onClick = {
                        val fullTail = runCatching { NativeBridge.nativeGetLogTail(400) }.getOrDefault(liveLogs)
                        val payload = buildString {
                            appendLine(statusText)
                            if (shellError != null) {
                                appendLine("ERROR: $shellError")
                            }
                            append(fullTail)
                        }
                        val cm = context.getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
                        cm.setPrimaryClip(ClipData.newPlainText("FFUBox Shell Log", payload))
                        copiedNotice = true
                    }
                )
                Spacer(modifier = Modifier.width(6.dp))
                MetroActionChip(
                    label = if (showLogs) "hide" else "log",
                    onClick = { showLogs = !showLogs }
                )
                Spacer(modifier = Modifier.width(6.dp))
                MetroActionChip(
                    label = "stop",
                    onClick = {
                        runCatching { NativeBridge.nativeStopShell() }
                        onDismiss()
                    }
                )
            }

            if (showLogs || shellError != null) {
                Box(
                    modifier = Modifier
                        .align(Alignment.BottomCenter)
                        .fillMaxWidth()
                        .height(220.dp)
                        .background(Color.Black.copy(alpha = 0.85f))
                        .border(BorderStroke(1.dp, MetroColors.TileBorder), RectangleShape)
                        .verticalScroll(rememberScrollState())
                        .padding(10.dp)
                ) {
                    Text(
                        text = buildString {
                            if (shellError != null) {
                                appendLine("ERROR: $shellError")
                                appendLine()
                            }
                            append(liveLogs.ifBlank { "(waiting for logs...)" })
                        },
                        style = MetroTypography.MonoLog,
                        softWrap = true
                    )
                }
            }
        }
    }
}

@Composable
private fun MetroTile(
    modifier: Modifier = Modifier,
    background: Color = MetroColors.Surface,
    borderColor: Color = Color.Transparent,
    content: @Composable () -> Unit
) {
    Box(
        modifier = modifier
            .background(background, RectangleShape)
            .then(
                if (borderColor != Color.Transparent) {
                    Modifier.border(BorderStroke(1.dp, borderColor), RectangleShape)
                } else {
                    Modifier
                }
            )
    ) {
        content()
    }
}

@Composable
private fun MetroActionChip(
    label: String,
    onClick: () -> Unit
) {
    Box(
        modifier = Modifier
            .background(Color.Black.copy(alpha = 0.35f), RectangleShape)
            .border(BorderStroke(1.dp, Color.White.copy(alpha = 0.7f)), RectangleShape)
            .clickable(onClick = onClick)
            .padding(horizontal = 12.dp, vertical = 6.dp)
    ) {
        Text(
            text = label,
            color = Color.White,
            fontSize = 12.sp,
            fontWeight = FontWeight.SemiBold
        )
    }
}
