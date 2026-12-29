package org.ffubox.app.ui

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.net.Uri
import android.view.SurfaceHolder
import android.view.SurfaceView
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
import androidx.compose.foundation.layout.imePadding
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.statusBarsPadding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.pager.HorizontalPager
import androidx.compose.foundation.pager.rememberPagerState
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.Switch
import androidx.compose.material3.SwitchDefaults
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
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
import org.json.JSONObject
import org.ffubox.app.FfuInspectResult
import org.ffubox.app.GuestRunResult
import org.ffubox.app.HostInfo
import org.ffubox.app.InstalledPackage
import org.ffubox.app.NativeBridge
import org.ffubox.app.PackageInstaller
import org.ffubox.app.StoreRepository
import java.io.File
import java.io.FileOutputStream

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

private fun findBestProfileDir(context: Context): File {
    val defaultDir = File(context.filesDir, "profiles/rm1085_10586")
    val roots = listOfNotNull(
        File(context.filesDir, "profiles"),
        context.getExternalFilesDir(null)?.let { File(it, "profiles") }
    )
    var firstValid: File? = null
    for (root in roots) {
        val children = root.listFiles()?.filter { it.isDirectory }?.sortedByDescending { it.lastModified() } ?: continue
        for (dir in children) {
            val hasNtdll = File(dir, "rootfs/Windows/System32/ntdll.dll").exists()
            if (!hasNtdll) continue
            if (firstValid == null) firstValid = dir
            val startDir = File(dir, "rootfs/Programs/Start")
            if (File(startDir, "starthost.exe").exists() || File(startDir, "StartHost.exe").exists()) {
                return dir
            }
        }
    }
    return firstValid ?: defaultDir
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
    var profileDir by remember { mutableStateOf(findBestProfileDir(context)) }
    val logFile = remember { File(context.filesDir, "logs/ffubox.log") }

    var hostInfo by remember { mutableStateOf(HostInfo()) }
    var profilePresent by remember { mutableStateOf(false) }
    var hasStartHost by remember { mutableStateOf(false) }
    var hasFltMc by remember { mutableStateOf(false) }
    var hasBootPrep by remember { mutableStateOf(false) }
    var enableFastmem by remember { mutableStateOf(true) }
    var showW10mShell by remember { mutableStateOf(false) }
    var isRunningGuest by remember { mutableStateOf(false) }
    var runningLabel by remember { mutableStateOf("") }
    var consoleResult by remember { mutableStateOf<GuestRunResult?>(null) }
    var selectedFfuUri by remember { mutableStateOf<Uri?>(null) }
    var ffuResult by remember { mutableStateOf<FfuInspectResult?>(null) }
    var isInspectingFfu by remember { mutableStateOf(false) }
    var isExtractingFfu by remember { mutableStateOf(false) }
    var extractProgressText by remember { mutableStateOf<String?>(null) }
    var installedPackages by remember { mutableStateOf<List<InstalledPackage>>(emptyList()) }
    var sideloadStatus by remember { mutableStateOf<String?>(null) }
    var logTail by remember { mutableStateOf("") }

    fun refreshProfileState(dirOverride: File? = null) {
        val active = dirOverride ?: findBestProfileDir(context)
        profileDir = active
        val sys32 = File(active, "rootfs/Windows/System32")
        val startDir = File(active, "rootfs/Programs/Start")
        profilePresent = File(sys32, "ntdll.dll").exists()
        hasStartHost = File(startDir, "starthost.exe").exists() || File(startDir, "StartHost.exe").exists()
        hasFltMc = File(sys32, "fltMC.exe").exists()
        hasBootPrep = File(sys32, "BootPrep.exe").exists()
        installedPackages = PackageInstaller.loadInstalled(active)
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
            refreshProfileState()
        }
    }

    val ffuPicker = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.OpenDocument()
    ) { uri: Uri? ->
        if (uri == null) return@rememberLauncherForActivityResult
        selectedFfuUri = uri
        isInspectingFfu = true
        extractProgressText = null
        scope.launch(Dispatchers.IO) {
            val result = try {
                context.contentResolver.openFileDescriptor(uri, "r")?.use { pfd ->
                    val json = NativeBridge.nativeInspectFfuFd(pfd.fd)
                    FfuInspectResult.fromJson(json)
                } ?: FfuInspectResult(ok = false, error = "Unable to open ParcelFileDescriptor for selected FFU")
            } catch (e: Exception) {
                FfuInspectResult(ok = false, error = e.message ?: "Failed to read FFU")
            }
            withContext(Dispatchers.Main) {
                isInspectingFfu = false
                ffuResult = result
                refreshLogs()
            }
        }
    }

    fun startFfuExtraction(info: FfuInspectResult) {
        val uri = selectedFfuUri ?: return
        if (isExtractingFfu) return
        isExtractingFfu = true
        extractProgressText = "Mounting MainOS NTFS..."
        val targetName = sanitizeProfileName(info.platformId, info.osVersion)
        val targetDir = File(context.filesDir, "profiles/$targetName")

        scope.launch(Dispatchers.IO) {
            val poller = launch {
                while (isExtractingFfu) {
                    val prog = runCatching { NativeBridge.nativeGetExtractProgress() }.getOrDefault("0|0")
                    val parts = prog.split('|')
                    val files = parts.getOrNull(0)?.toLongOrNull() ?: 0L
                    if (files > 0) {
                        withContext(Dispatchers.Main) {
                            extractProgressText = "Extracting MainOS rootfs... ($files files)"
                        }
                    }
                    delay(300L)
                }
            }
            val resJson = try {
                context.contentResolver.openFileDescriptor(uri, "r")?.use { pfd ->
                    NativeBridge.nativeExtractFfuProfileFd(pfd.fd, targetDir.absolutePath)
                } ?: """{"ok":false,"error":"Unable to reopen FFU file descriptor"}"""
            } catch (e: Exception) {
                """{"ok":false,"error":"${e.message?.replace("\"", "'") ?: "Extraction failed"}"}"""
            }
            isExtractingFfu = false
            poller.cancel()

            val jo = runCatching { JSONObject(resJson) }.getOrNull()
            val ok = jo?.optBoolean("ok", false) ?: false
            val msg = if (ok) {
                val files = jo?.optLong("filesExtracted", 0L) ?: 0L
                val mb = (jo?.optLong("bytesWritten", 0L) ?: 0L) / (1024L * 1024L)
                "Extracted $files files (${mb}MB) → ${targetDir.name}"
            } else {
                "Extract failed: ${jo?.optString("error", resJson) ?: resJson}"
            }
            withContext(Dispatchers.Main) {
                extractProgressText = msg
                if (ok) {
                    refreshProfileState(targetDir)
                    Toast.makeText(context, "Profile ${targetDir.name} ready to boot!", Toast.LENGTH_LONG).show()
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

    val pivots = listOf("start", "store", "settings")
    val pagerState = rememberPagerState(pageCount = { pivots.size })

    Column(
        modifier = Modifier
            .fillMaxSize()
            .background(MetroColors.Background)
            .statusBarsPadding()
            .navigationBarsPadding()
            .imePadding()
            .padding(top = 12.dp)
    ) {
        // Windows Phone Pivot Header
        Column(modifier = Modifier.padding(horizontal = 20.dp)) {
            Text(text = "FFUBOX", style = MetroTypography.AppKicker)
            Spacer(modifier = Modifier.height(2.dp))
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .horizontalScroll(rememberScrollState()),
                horizontalArrangement = Arrangement.spacedBy(22.dp)
            ) {
                pivots.forEachIndexed { index, title ->
                    val active = pagerState.currentPage == index
                    Text(
                        text = title,
                        style = if (active) MetroTypography.PivotActive else MetroTypography.PivotInactive,
                        modifier = Modifier.clickable {
                            scope.launch { pagerState.animateScrollToPage(index) }
                        }
                    )
                }
            }
        }

        Spacer(modifier = Modifier.height(14.dp))

        HorizontalPager(
            state = pagerState,
            modifier = Modifier
                .fillMaxSize()
                .weight(1f)
        ) { page ->
            when (page) {
                0 -> StartPivot(
                    hostInfo = hostInfo,
                    profileDir = profileDir,
                    profilePresent = profilePresent,
                    hasStartHost = hasStartHost,
                    hasFltMc = hasFltMc,
                    hasBootPrep = hasBootPrep,
                    enableFastmem = enableFastmem,
                    isRunningGuest = isRunningGuest,
                    runningLabel = runningLabel,
                    isInspectingFfu = isInspectingFfu,
                    onBootW10mShell = { showW10mShell = true },
                    onRunFltMc = { launchGuestExe("fltMC.exe", "/?", subsystem = 3) },
                    onRunBootPrep = { launchGuestExe("BootPrep.exe", "", subsystem = 2) },
                    onPickFfu = { ffuPicker.launch(arrayOf("*/*")) },
                    onRescanProfile = {
                        refreshProfileState()
                        Toast.makeText(
                            context,
                            if (profilePresent) "Profile ${profileDir.name} detected" else "No profile found in profiles/ (import .ffu or drop in external files)",
                            Toast.LENGTH_SHORT
                        ).show()
                    }
                )
                1 -> StorePivot(
                    installedPackages = installedPackages,
                    sideloadStatus = sideloadStatus,
                    repositories = DEFAULT_REPOS,
                    onSideload = { packagePicker.launch(arrayOf("*/*")) }
                )
                2 -> SettingsPivot(
                    enableFastmem = enableFastmem,
                    onToggleFastmem = { enableFastmem = it },
                    logTail = logTail,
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

    // FFU Inspector Dialog
    ffuResult?.let { info ->
        FfuInspectDialog(
            info = info,
            isExtracting = isExtractingFfu,
            extractProgressText = extractProgressText,
            onExtractProfile = { startFfuExtraction(info) },
            onDismiss = {
                if (!isExtractingFfu) {
                    ffuResult = null
                    extractProgressText = null
                }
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
private fun StartPivot(
    hostInfo: HostInfo,
    profileDir: File,
    profilePresent: Boolean,
    hasStartHost: Boolean,
    hasFltMc: Boolean,
    hasBootPrep: Boolean,
    enableFastmem: Boolean,
    isRunningGuest: Boolean,
    runningLabel: String,
    isInspectingFfu: Boolean,
    onBootW10mShell: () -> Unit,
    onRunFltMc: () -> Unit,
    onRunBootPrep: () -> Unit,
    onPickFfu: () -> Unit,
    onRescanProfile: () -> Unit
) {
    Column(
        modifier = Modifier
            .fillMaxSize()
            .verticalScroll(rememberScrollState())
            .padding(horizontal = 20.dp, vertical = 4.dp),
        verticalArrangement = Arrangement.spacedBy(10.dp)
    ) {
        // Wide Live Tile: System / JIT
        MetroTile(
            modifier = Modifier.fillMaxWidth(),
            background = MetroColors.Accent
        ) {
            Column(modifier = Modifier.padding(16.dp)) {
                Text("SYSTEM / JIT ENGINE", style = MetroTypography.TileCaption)
                Spacer(modifier = Modifier.height(6.dp))
                Text(
                    text = if (hostInfo.tier.contains("Dynarmic", ignoreCase = true))
                        "Dynarmic ARM32→ARM64 JIT"
                    else
                        hostInfo.tier,
                    style = MetroTypography.TileTitle
                )
                Spacer(modifier = Modifier.height(8.dp))
                Text(
                    text = "Arch: ${hostInfo.arch}   Page: ${hostInfo.hostPageSize}B   AArch32 EL0: ${hostInfo.aarch32El0}",
                    style = MetroTypography.TileValue
                )
                Text(
                    text = "W^X mprotect: ${hostInfo.wxMprotect}   memfd dual: ${hostInfo.wxMemfdDual}   fastmem: ${if (enableFastmem) "ON" else "OFF"}",
                    style = MetroTypography.TileCaption
                )
            }
        }

        // Wide Live Tile: Active Profile
        MetroTile(
            modifier = Modifier
                .fillMaxWidth()
                .clickable(onClick = onRescanProfile),
            background = if (profilePresent) Color(0xFF005A9E) else Color(0xFF1A1A1A),
            borderColor = if (profilePresent) MetroColors.Accent else Color(0xFF3A3A3A)
        ) {
            Column(modifier = Modifier.padding(16.dp)) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically
                ) {
                    Text("ACTIVE PROFILE", style = MetroTypography.TileCaption)
                    Text(
                        text = if (profilePresent) "READY" else "MISSING",
                        color = if (profilePresent) Color(0xFF7CFC00) else MetroColors.Warning,
                        fontSize = 11.sp,
                        fontWeight = FontWeight.Bold
                    )
                }
                Spacer(modifier = Modifier.height(6.dp))
                Text("${profileDir.name} (W10M)", style = MetroTypography.TileTitle)
                Spacer(modifier = Modifier.height(4.dp))
                Text(
                    text = profileDir.absolutePath,
                    style = MetroTypography.MonoLog.copy(color = Color.White.copy(alpha = 0.72f))
                )
                Spacer(modifier = Modifier.height(10.dp))
                Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                    MetroActionChip(
                        label = if (isInspectingFfu) "inspecting..." else "import / inspect .ffu",
                        onClick = onPickFfu
                    )
                    MetroActionChip(
                        label = "rescan",
                        onClick = onRescanProfile
                    )
                }
            }
        }

        // Wide Live Tile: Boot W10M Shell (StartHost.exe -> ANativeWindow SurfaceView)
        MetroTile(
            modifier = Modifier
                .fillMaxWidth()
                .clickable(enabled = !isRunningGuest, onClick = onBootW10mShell),
            background = if (hasStartHost) Color(0xFF107C10) else Color(0xFF1A1A1A),
            borderColor = if (hasStartHost) Color(0xFF2EA043) else Color(0xFF3A3A3A)
        ) {
            Column(modifier = Modifier.padding(16.dp)) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically
                ) {
                    Text("W10M SHELL • LIVE D3D11 SURFACE", style = MetroTypography.TileCaption)
                    Text(
                        text = if (hasStartHost) "1440×2560 • 400%" else "NO STARTHOST",
                        color = if (hasStartHost) Color(0xFF98FB98) else MetroColors.Warning,
                        fontSize = 11.sp,
                        fontWeight = FontWeight.Bold
                    )
                }
                Spacer(modifier = Modifier.height(6.dp))
                Text("Boot W10M Shell (StartHost.exe)", style = MetroTypography.TileTitle)
                Spacer(modifier = Modifier.height(4.dp))
                Text(
                    text = if (hasStartHost)
                        "Launches sihost.exe + StartHost.exe with real DXGI VSync onto ANativeWindow"
                    else
                        "Push rm1085_10586 profile (rootfs/Programs/Start/starthost.exe) to boot",
                    style = MetroTypography.TileCaption
                )
            }
        }

        // 2x1 Action Tiles: fltMC.exe & BootPrep.exe
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(10.dp)
        ) {
            MetroTile(
                modifier = Modifier
                    .weight(1f)
                    .height(142.dp)
                    .clickable(enabled = !isRunningGuest, onClick = onRunFltMc),
                background = if (hasFltMc) MetroColors.AccentDark else Color(0xFF1A1A1A),
                borderColor = if (hasFltMc) MetroColors.Accent else Color(0xFF333333)
            ) {
                Box(
                    modifier = Modifier
                        .fillMaxSize()
                        .padding(14.dp)
                ) {
                    Text(
                        text = "WIN32 CUI • SUBSYS 3",
                        style = MetroTypography.TileCaption,
                        modifier = Modifier.align(Alignment.TopStart)
                    )
                    if (isRunningGuest && runningLabel == "fltMC.exe") {
                        CircularProgressIndicator(
                            color = Color.White,
                            strokeWidth = 2.dp,
                            modifier = Modifier
                                .size(26.dp)
                                .align(Alignment.Center)
                        )
                    }
                    Column(modifier = Modifier.align(Alignment.BottomStart)) {
                        Text("fltMC.exe", style = MetroTypography.TileTitle)
                        Text(
                            text = if (hasFltMc) "tap to run /?" else "push profile first",
                            style = MetroTypography.TileCaption
                        )
                    }
                }
            }

            MetroTile(
                modifier = Modifier
                    .weight(1f)
                    .height(142.dp)
                    .clickable(enabled = !isRunningGuest, onClick = onRunBootPrep),
                background = if (hasBootPrep) Color(0xFF0063B1) else Color(0xFF1A1A1A),
                borderColor = if (hasBootPrep) MetroColors.Accent else Color(0xFF333333)
            ) {
                Box(
                    modifier = Modifier
                        .fillMaxSize()
                        .padding(14.dp)
                ) {
                    Text(
                        text = "NATIVE NT • SUBSYS 2",
                        style = MetroTypography.TileCaption,
                        modifier = Modifier.align(Alignment.TopStart)
                    )
                    if (isRunningGuest && runningLabel == "BootPrep.exe") {
                        CircularProgressIndicator(
                            color = Color.White,
                            strokeWidth = 2.dp,
                            modifier = Modifier
                                .size(26.dp)
                                .align(Alignment.Center)
                        )
                    }
                    Column(modifier = Modifier.align(Alignment.BottomStart)) {
                        Text("BootPrep.exe", style = MetroTypography.TileTitle)
                        Text(
                            text = if (hasBootPrep) "tap to execute" else "push profile first",
                            style = MetroTypography.TileCaption
                        )
                    }
                }
            }
        }

        // Phase status footer tile
        MetroTile(
            modifier = Modifier.fillMaxWidth(),
            background = MetroColors.Surface,
            borderColor = MetroColors.TileBorder
        ) {
            Column(modifier = Modifier.padding(14.dp)) {
                Text("RUNTIME PIPELINE", style = MetroTypography.SectionHeader)
                Spacer(modifier = Modifier.height(4.dp))
                Text(
                    text = "Phase 3A verified on arm64-v8a hardware (0 UNIMPLs, 0 crashes). Use Store pivot to sideload .appx/.xap into overlay/WindowsApps.",
                    style = MetroTypography.TileValue.copy(color = MetroColors.TextSecondary)
                )
            }
        }

        Spacer(modifier = Modifier.height(20.dp))
    }
}

@Composable
private fun StorePivot(
    installedPackages: List<InstalledPackage>,
    sideloadStatus: String?,
    repositories: List<StoreRepository>,
    onSideload: () -> Unit
) {
    Column(
        modifier = Modifier
            .fillMaxSize()
            .verticalScroll(rememberScrollState())
            .padding(horizontal = 20.dp, vertical = 4.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp)
    ) {
        Text("windows phone store (mvp)", style = MetroTypography.SectionHeader)

        MetroTile(
            modifier = Modifier
                .fillMaxWidth()
                .clickable(onClick = onSideload),
            background = MetroColors.Accent
        ) {
            Column(modifier = Modifier.padding(16.dp)) {
                Text("SIDELOAD .APPX / .XAP", style = MetroTypography.TileCaption)
                Spacer(modifier = Modifier.height(4.dp))
                Text("install package from storage", style = MetroTypography.TileTitle)
                Spacer(modifier = Modifier.height(4.dp))
                Text(
                    text = "Parses AppxManifest.xml (DisplayName, PFN, Version, Arch, Executable, PackageDependency) and extracts to overlay/Program Files/WindowsApps/",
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

        Spacer(modifier = Modifier.height(4.dp))
        Text("installed packages (${installedPackages.size})", style = MetroTypography.SectionHeader)

        if (installedPackages.isEmpty()) {
            MetroTile(
                modifier = Modifier.fillMaxWidth(),
                background = MetroColors.Surface,
                borderColor = MetroColors.TileBorder
            ) {
                Text(
                    text = "No sideloaded packages yet. Tap the blue tile above to pick a .appx or .xap.",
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
                        if (pkg.dependencies.isNotEmpty()) {
                            Spacer(modifier = Modifier.height(4.dp))
                            Text(
                                text = "Dependencies: " + pkg.dependencies.joinToString { "${it.name} (>=${it.minVersion})" },
                                style = MetroTypography.MonoLog.copy(color = MetroColors.TextSecondary)
                            )
                        }
                    }
                }
            }
        }

        Spacer(modifier = Modifier.height(6.dp))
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
private fun SettingsPivot(
    enableFastmem: Boolean,
    onToggleFastmem: (Boolean) -> Unit,
    logTail: String,
    onRefreshLogs: () -> Unit,
    onClearLogs: () -> Unit,
    onCopyLogs: () -> Unit
) {
    Column(
        modifier = Modifier
            .fillMaxSize()
            .padding(horizontal = 20.dp, vertical = 4.dp),
        verticalArrangement = Arrangement.spacedBy(10.dp)
    ) {
        Text("jit & runtime", style = MetroTypography.SectionHeader)

        MetroTile(
            modifier = Modifier.fillMaxWidth(),
            background = MetroColors.Surface,
            borderColor = MetroColors.TileBorder
        ) {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(horizontal = 14.dp, vertical = 10.dp),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically
            ) {
                Column(modifier = Modifier.weight(1f)) {
                    Text("Dynarmic fastmem", style = MetroTypography.TileValue.copy(fontWeight = FontWeight.SemiBold))
                    Text(
                        "Direct 4GB arena offset addressing (disable for slow-path debugging)",
                        style = MetroTypography.TileCaption.copy(color = MetroColors.TextSecondary)
                    )
                }
                Spacer(modifier = Modifier.width(12.dp))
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

        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically
        ) {
            Text("diagnostic log tail", style = MetroTypography.SectionHeader)
            Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                MetroActionChip(label = "refresh", onClick = onRefreshLogs)
                MetroActionChip(label = "copy log", onClick = onCopyLogs)
                MetroActionChip(label = "clear", onClick = onClearLogs)
            }
        }

        Box(
            modifier = Modifier
                .fillMaxWidth()
                .weight(1f)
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

        Spacer(modifier = Modifier.height(12.dp))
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
        properties = DialogProperties(usePlatformDefaultWidth = false, decorFitsSystemWindows = true)
    ) {
        Column(
            modifier = Modifier
                .fillMaxSize()
                .statusBarsPadding()
                .navigationBarsPadding()
                .imePadding()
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
                    text = "terminated=${result.terminated}",
                    color = MetroColors.TextSecondary,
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
private fun FfuInspectDialog(
    info: FfuInspectResult,
    isExtracting: Boolean,
    extractProgressText: String?,
    onExtractProfile: () -> Unit,
    onDismiss: () -> Unit
) {
    val hasMainOs = info.ok && info.partitions.any { it.name.equals("MainOS", ignoreCase = true) }
    Dialog(
        onDismissRequest = onDismiss,
        properties = DialogProperties(usePlatformDefaultWidth = false, decorFitsSystemWindows = true)
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .statusBarsPadding()
                .navigationBarsPadding()
                .imePadding()
                .padding(16.dp)
                .background(Color(0xFF050505))
                .border(BorderStroke(2.dp, MetroColors.Accent), RectangleShape)
                .padding(16.dp)
        ) {
            Text("FFU INSPECTOR", style = MetroTypography.SectionHeader)
            Spacer(modifier = Modifier.height(8.dp))
            if (!info.ok) {
                Box(
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(160.dp)
                        .verticalScroll(rememberScrollState())
                ) {
                    Text(
                        text = info.error,
                        style = MetroTypography.MonoLog.copy(color = MetroColors.Danger),
                        softWrap = true
                    )
                }
            } else {
                Text("Platform ID: ${info.platformId}", style = MetroTypography.TileValue)
                if (info.osVersion.isNotBlank()) {
                    Text("OS Version: ${info.osVersion}", style = MetroTypography.TileValue)
                }
                Text(
                    "Store v${info.storeVersion} • block=${info.blockSizeBytes}B • chunk=${info.chunkSizeBytes}B • mapped=${info.mappedBlockCount}",
                    style = MetroTypography.TileCaption.copy(color = MetroColors.TextSecondary)
                )
                Spacer(modifier = Modifier.height(10.dp))
                Text("Partitions (${info.partitions.size})", style = MetroTypography.SectionHeader)
                Spacer(modifier = Modifier.height(4.dp))
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(200.dp)
                        .verticalScroll(rememberScrollState()),
                    verticalArrangement = Arrangement.spacedBy(4.dp)
                ) {
                    info.partitions.forEach { p ->
                        val sizeMb = p.sizeBytes / (1024 * 1024)
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .background(MetroColors.Surface)
                                .padding(horizontal = 8.dp, vertical = 6.dp),
                            horizontalArrangement = Arrangement.SpaceBetween
                        ) {
                            Text(
                                text = p.name,
                                style = MetroTypography.MonoLog,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis
                            )
                            Text(
                                text = "${p.fs} • ${sizeMb}MB",
                                style = MetroTypography.MonoLog.copy(color = MetroColors.Accent)
                            )
                        }
                    }
                }
                if (extractProgressText != null) {
                    Spacer(modifier = Modifier.height(10.dp))
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(10.dp)
                    ) {
                        if (isExtracting) {
                            CircularProgressIndicator(
                                color = MetroColors.Accent,
                                strokeWidth = 2.dp,
                                modifier = Modifier.size(18.dp)
                            )
                        }
                        Text(
                            text = extractProgressText,
                            style = MetroTypography.MonoLog.copy(
                                color = if (extractProgressText.startsWith("Extract failed")) MetroColors.Danger else Color(0xFF7CFC00)
                            ),
                            softWrap = true
                        )
                    }
                }
            }
            Spacer(modifier = Modifier.height(12.dp))
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.End
            ) {
                if (hasMainOs && !isExtracting) {
                    MetroActionChip(label = "extract profile", onClick = onExtractProfile)
                    Spacer(modifier = Modifier.width(10.dp))
                }
                MetroActionChip(
                    label = if (isExtracting) "extracting..." else "close",
                    onClick = { if (!isExtracting) onDismiss() }
                )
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
    var frameCount by remember { mutableIntStateOf(0) }
    var statusText by remember { mutableStateOf("Booting sihost.exe → StartHost.exe...") }
    var shellError by remember { mutableStateOf<String?>(null) }
    var showLogs by remember { mutableStateOf(false) }
    var liveLogs by remember { mutableStateOf("") }

    DisposableEffect(Unit) {
        onDispose {
            runCatching { NativeBridge.nativeStopShell() }
            runCatching { NativeBridge.nativeSetSurface(null) }
        }
    }

    LaunchedEffect(profileDir, enableFastmem) {
        // Launch W10M shell on a background IO thread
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

        // Poll live frame count & logs while dialog is open
        while (true) {
            val fc = runCatching { NativeBridge.nativeGetShellFrameCount() }.getOrDefault(0)
            frameCount = fc
            if (fc > 0 && shellError == null) {
                statusText = "LIVE • $fc frames • 1440×2560"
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
        properties = DialogProperties(usePlatformDefaultWidth = false)
    ) {
        Box(
            modifier = Modifier
                .fillMaxSize()
                .background(Color.Black)
        ) {
            // Centered 9:16 SurfaceView receiving live 1440x2560 RGBA frames via ANativeWindow
            AndroidView(
                modifier = Modifier
                    .align(Alignment.Center)
                    .fillMaxSize()
                    .aspectRatio(9f / 16f, matchHeightConstraintsFirst = true),
                factory = { ctx ->
                    SurfaceView(ctx).apply {
                        holder.addCallback(object : SurfaceHolder.Callback {
                            override fun surfaceCreated(holder: SurfaceHolder) {
                                runCatching { NativeBridge.nativeSetSurface(holder.surface) }
                            }

                            override fun surfaceChanged(
                                holder: SurfaceHolder,
                                format: Int,
                                width: Int,
                                height: Int
                            ) {
                                runCatching { NativeBridge.nativeSetSurface(holder.surface) }
                            }

                            override fun surfaceDestroyed(holder: SurfaceHolder) {
                                runCatching { NativeBridge.nativeSetSurface(null) }
                            }
                        })
                    }
                }
            )

            // Top translucent HUD bar
            Row(
                modifier = Modifier
                    .align(Alignment.TopCenter)
                    .fillMaxWidth()
                    .background(Color.Black.copy(alpha = 0.65f))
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
                Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    MetroActionChip(
                        label = if (showLogs) "hide logs" else "logs",
                        onClick = {
                            showLogs = !showLogs
                            if (showLogs) {
                                liveLogs = runCatching { NativeBridge.nativeGetLogTail(100) }.getOrDefault("")
                            }
                        }
                    )
                    MetroActionChip(
                        label = "stop",
                        onClick = {
                            runCatching { NativeBridge.nativeStopShell() }
                            onDismiss()
                        }
                    )
                }
            }

            // Optional toggleable diagnostic log overlay
            if (showLogs || shellError != null) {
                Box(
                    modifier = Modifier
                        .align(Alignment.BottomCenter)
                        .fillMaxWidth()
                        .height(260.dp)
                        .background(Color(0xE60A0A0A))
                        .border(BorderStroke(1.dp, MetroColors.Accent), RectangleShape)
                        .padding(10.dp)
                        .verticalScroll(rememberScrollState())
                ) {
                    Text(
                        text = if (liveLogs.isNotBlank()) liveLogs else (shellError ?: "Waiting for logs..."),
                        style = MetroTypography.MonoLog.copy(color = Color.White.copy(alpha = 0.9f))
                    )
                }
            }
        }
    }
}

@Composable
private fun MetroTile(
    modifier: Modifier = Modifier,
    background: Color = MetroColors.Accent,
    borderColor: Color = background,
    content: @Composable () -> Unit
) {
    Box(
        modifier = modifier
            .background(background, RectangleShape)
            .border(BorderStroke(1.dp, borderColor), RectangleShape)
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
            .border(BorderStroke(1.5.dp, Color.White.copy(alpha = 0.85f)), RectangleShape)
            .clickable(onClick = onClick)
            .padding(horizontal = 10.dp, vertical = 5.dp)
    ) {
        Text(
            text = label,
            color = Color.White,
            fontSize = 12.sp,
            fontWeight = FontWeight.Normal
        )
    }
}
