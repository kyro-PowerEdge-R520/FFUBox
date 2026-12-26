package org.ffubox.app

import android.content.Context
import android.net.Uri
import android.util.Xml
import org.json.JSONArray
import org.json.JSONObject
import org.xmlpull.v1.XmlPullParser
import java.io.ByteArrayInputStream
import java.io.File
import java.io.FileOutputStream
import java.security.MessageDigest
import java.util.zip.ZipInputStream

object PackageInstaller {
    private const val REGISTRY_FILE = "installed_packages.json"

    fun appsRootDir(profileDir: File): File =
        File(profileDir, "overlay/Program Files/WindowsApps")

    fun loadInstalled(profileDir: File): List<InstalledPackage> {
        val regFile = File(profileDir, REGISTRY_FILE)
        if (!regFile.exists()) return emptyList()
        return try {
            val arr = JSONArray(regFile.readText())
            buildList {
                for (i in 0 until arr.length()) {
                    val obj = arr.optJSONObject(i) ?: continue
                    val depsArr = obj.optJSONArray("dependencies") ?: JSONArray()
                    val deps = buildList {
                        for (j in 0 until depsArr.length()) {
                            val d = depsArr.optJSONObject(j) ?: continue
                            add(
                                PackageDependency(
                                    name = d.optString("name"),
                                    minVersion = d.optString("minVersion"),
                                    publisher = d.optString("publisher")
                                )
                            )
                        }
                    }
                    add(
                        InstalledPackage(
                            displayName = obj.optString("displayName"),
                            packageFamilyName = obj.optString("packageFamilyName"),
                            version = obj.optString("version"),
                            processorArchitecture = obj.optString("processorArchitecture"),
                            executable = obj.optString("executable"),
                            dependencies = deps,
                            installPath = obj.optString("installPath")
                        )
                    )
                }
            }
        } catch (_: Exception) {
            emptyList()
        }
    }

    private fun saveInstalled(profileDir: File, list: List<InstalledPackage>) {
        profileDir.mkdirs()
        val arr = JSONArray()
        for (pkg in list) {
            val depsArr = JSONArray()
            for (dep in pkg.dependencies) {
                depsArr.put(
                    JSONObject()
                        .put("name", dep.name)
                        .put("minVersion", dep.minVersion)
                        .put("publisher", dep.publisher)
                )
            }
            arr.put(
                JSONObject()
                    .put("displayName", pkg.displayName)
                    .put("packageFamilyName", pkg.packageFamilyName)
                    .put("version", pkg.version)
                    .put("processorArchitecture", pkg.processorArchitecture)
                    .put("executable", pkg.executable)
                    .put("installPath", pkg.installPath)
                    .put("dependencies", depsArr)
            )
        }
        File(profileDir, REGISTRY_FILE).writeText(arr.toString(2))
    }

    /**
     * Opens a .appx / .appxbundle / .xap archive via SAF, parses AppxManifest.xml
     * (or WMAppManifest.xml fallback), and extracts files into:
     *   overlay/Program Files/WindowsApps/<PackageFamilyName>/
     */
    fun sideloadFromUri(context: Context, uri: Uri, profileDir: File): Result<InstalledPackage> {
        return try {
            var manifestXml: ByteArray? = null
            var isLegacyXap = false

            // First pass: locate and parse manifest
            context.contentResolver.openInputStream(uri)?.use { stream ->
                ZipInputStream(stream).use { zis ->
                    var entry = zis.nextEntry
                    while (entry != null) {
                        val lower = entry.name.lowercase()
                        if (!entry.isDirectory && (lower == "appxmanifest.xml" || lower.endsWith("/appxmanifest.xml"))) {
                            manifestXml = zis.readBytes()
                            isLegacyXap = false
                            break
                        }
                        if (!entry.isDirectory && lower == "wmappmanifest.xml" && manifestXml == null) {
                            manifestXml = zis.readBytes()
                            isLegacyXap = true
                        }
                        zis.closeEntry()
                        entry = zis.nextEntry
                    }
                }
            } ?: return Result.failure(IllegalStateException("Could not open selected package URI"))

            val xmlBytes = manifestXml
                ?: return Result.failure(IllegalArgumentException("Archive does not contain AppxManifest.xml or WMAppManifest.xml"))

            val parsed = if (isLegacyXap) {
                parseLegacyXapManifest(xmlBytes)
            } else {
                parseAppxManifest(xmlBytes)
            }

            val destDir = File(appsRootDir(profileDir), parsed.packageFamilyName)
            if (destDir.exists()) {
                destDir.deleteRecursively()
            }
            destDir.mkdirs()

            // Second pass: extract package payload safely
            val canonicalDest = destDir.canonicalPath + File.separator
            context.contentResolver.openInputStream(uri)?.use { stream ->
                ZipInputStream(stream).use { zis ->
                    val buffer = ByteArray(16 * 1024)
                    var entry = zis.nextEntry
                    while (entry != null) {
                        val outFile = File(destDir, entry.name)
                        if (!outFile.canonicalPath.startsWith(canonicalDest)) {
                            zis.closeEntry()
                            entry = zis.nextEntry
                            continue
                        }
                        if (entry.isDirectory) {
                            outFile.mkdirs()
                        } else {
                            outFile.parentFile?.mkdirs()
                            FileOutputStream(outFile).use { fos ->
                                while (true) {
                                    val count = zis.read(buffer)
                                    if (count <= 0) break
                                    fos.write(buffer, 0, count)
                                }
                            }
                        }
                        zis.closeEntry()
                        entry = zis.nextEntry
                    }
                }
            }

            val installed = parsed.copy(installPath = destDir.absolutePath)
            val updated = loadInstalled(profileDir)
                .filterNot { it.packageFamilyName.equals(installed.packageFamilyName, ignoreCase = true) } + installed
            saveInstalled(profileDir, updated)

            Result.success(installed)
        } catch (e: Exception) {
            Result.failure(e)
        }
    }

    private fun parseAppxManifest(bytes: ByteArray): InstalledPackage {
        var identityName = ""
        var publisher = ""
        var version = "0.0.0.0"
        var arch = "neutral"
        var displayName = ""
        var executable = ""
        val dependencies = mutableListOf<PackageDependency>()

        val parser = Xml.newPullParser()
        parser.setFeature(XmlPullParser.FEATURE_PROCESS_NAMESPACES, true)
        parser.setInput(ByteArrayInputStream(bytes), "UTF-8")

        var event = parser.eventType
        var inProperties = false
        var currentTag = ""

        while (event != XmlPullParser.END_DOCUMENT) {
            when (event) {
                XmlPullParser.START_TAG -> {
                    val tag = parser.name ?: ""
                    currentTag = tag
                    when (tag) {
                        "Identity" -> {
                            identityName = parser.getAttributeValue(null, "Name") ?: identityName
                            publisher = parser.getAttributeValue(null, "Publisher") ?: publisher
                            version = parser.getAttributeValue(null, "Version") ?: version
                            arch = parser.getAttributeValue(null, "ProcessorArchitecture") ?: arch
                        }
                        "Properties" -> inProperties = true
                        "Application" -> {
                            if (executable.isBlank()) {
                                executable = parser.getAttributeValue(null, "Executable") ?: ""
                            }
                        }
                        "PackageDependency" -> {
                            dependencies.add(
                                PackageDependency(
                                    name = parser.getAttributeValue(null, "Name") ?: "",
                                    minVersion = parser.getAttributeValue(null, "MinVersion") ?: "",
                                    publisher = parser.getAttributeValue(null, "Publisher") ?: ""
                                )
                            )
                        }
                    }
                }
                XmlPullParser.TEXT -> {
                    if (inProperties && currentTag == "DisplayName" && displayName.isBlank()) {
                        displayName = parser.text?.trim().orEmpty()
                    }
                }
                XmlPullParser.END_TAG -> {
                    if (parser.name == "Properties") {
                        inProperties = false
                    }
                    currentTag = ""
                }
            }
            event = parser.next()
        }

        val safeName = identityName.ifBlank { "UnknownPackage" }
        val pfn = computePackageFamilyName(safeName, publisher)
        return InstalledPackage(
            displayName = displayName.ifBlank { safeName },
            packageFamilyName = pfn,
            version = version,
            processorArchitecture = arch,
            executable = executable.ifBlank { "(none)" },
            dependencies = dependencies,
            installPath = ""
        )
    }

    private fun parseLegacyXapManifest(bytes: ByteArray): InstalledPackage {
        var title = "Legacy XAP App"
        var version = "1.0.0.0"
        var productId = "xap_app"
        var executable = "TaskHost.exe"

        val parser = Xml.newPullParser()
        parser.setFeature(XmlPullParser.FEATURE_PROCESS_NAMESPACES, true)
        parser.setInput(ByteArrayInputStream(bytes), "UTF-8")

        var event = parser.eventType
        while (event != XmlPullParser.END_DOCUMENT) {
            if (event == XmlPullParser.START_TAG) {
                when (parser.name) {
                    "App" -> {
                        title = parser.getAttributeValue(null, "Title") ?: title
                        version = parser.getAttributeValue(null, "Version") ?: version
                        productId = parser.getAttributeValue(null, "ProductID") ?: productId
                    }
                    "DefaultTask" -> {
                        executable = parser.getAttributeValue(null, "NavigationPage") ?: executable
                    }
                }
            }
            event = parser.next()
        }

        val sanitized = productId.replace(Regex("[^A-Za-z0-9._-]"), "")
        return InstalledPackage(
            displayName = title,
            packageFamilyName = "XAP.$sanitized",
            version = version,
            processorArchitecture = "arm (WP7/8 XAP)",
            executable = executable,
            dependencies = emptyList(),
            installPath = ""
        )
    }

    private fun computePackageFamilyName(name: String, publisher: String): String {
        val cleanName = name.replace(Regex("[^A-Za-z0-9._-]"), "_")
        if (publisher.isBlank()) return cleanName
        val hash = MessageDigest.getInstance("SHA-256")
            .digest(publisher.toByteArray(Charsets.UTF_8))
        val suffix = buildString {
            for (i in 0 until 6) {
                append("%02x".format(hash[i]))
            }
        }
        return "${cleanName}_$suffix"
    }
}
