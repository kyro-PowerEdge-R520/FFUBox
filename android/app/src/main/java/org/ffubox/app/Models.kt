package org.ffubox.app

import org.json.JSONArray
import org.json.JSONObject

data class HostInfo(
    val raw: String = "",
    val arch: String = "unknown",
    val hostPageSize: Int = 4096,
    val aarch32El0: String = "no",
    val wxMprotect: String = "no",
    val wxMemfdDual: String = "no",
    val tier: String = "Unknown"
) {
    companion object {
        fun parse(raw: String): HostInfo {
            fun extract(key: String): String? {
                val quoted = Regex("""$key="([^"]*)"""").find(raw)?.groupValues?.get(1)
                if (quoted != null) return quoted
                return Regex("""$key=([^\s]+)""").find(raw)?.groupValues?.get(1)
            }
            return HostInfo(
                raw = raw,
                arch = extract("arch") ?: "arm64",
                hostPageSize = extract("host_page_size")?.toIntOrNull() ?: 4096,
                aarch32El0 = extract("aarch32_el0") ?: "no",
                wxMprotect = extract("wx_mprotect") ?: "no",
                wxMemfdDual = extract("wx_memfd_dual") ?: "no",
                tier = extract("tier") ?: raw.ifBlank { "Unknown" }
            )
        }
    }
}

data class GuestRunResult(
    val exeName: String,
    val args: String,
    val ok: Boolean,
    val terminated: Boolean,
    val exitCode: Int,
    val hitUnimpl: Boolean,
    val stdout: String,
    val lastError: String,
    val logs: List<String>
) {
    companion object {
        fun fromJson(exeName: String, args: String, json: String): GuestRunResult {
            return try {
                val obj = JSONObject(json)
                val logArr: JSONArray = obj.optJSONArray("logs") ?: JSONArray()
                val logList = buildList {
                    for (i in 0 until logArr.length()) {
                        add(logArr.optString(i))
                    }
                }
                GuestRunResult(
                    exeName = exeName,
                    args = args,
                    ok = obj.optBoolean("ok", false),
                    terminated = obj.optBoolean("terminated", false),
                    exitCode = obj.optInt("exitCode", -1),
                    hitUnimpl = obj.optBoolean("hitUnimpl", false),
                    stdout = obj.optString("stdout", ""),
                    lastError = obj.optString("lastError", ""),
                    logs = logList
                )
            } catch (e: Exception) {
                GuestRunResult(
                    exeName = exeName,
                    args = args,
                    ok = false,
                    terminated = false,
                    exitCode = -1,
                    hitUnimpl = false,
                    stdout = "",
                    lastError = "JSON parse error: ${e.message}\nRaw: $json",
                    logs = emptyList()
                )
            }
        }
    }
}

data class FfuPartitionInfo(
    val name: String,
    val fs: String,
    val sizeBytes: Long,
    val firstLba: Long,
    val lastLba: Long
)

data class FfuInspectResult(
    val ok: Boolean,
    val error: String = "",
    val platformId: String = "",
    val osVersion: String = "",
    val storeVersion: String = "",
    val blockSizeBytes: Int = 0,
    val chunkSizeBytes: Int = 0,
    val mappedBlockCount: Long = 0,
    val partitions: List<FfuPartitionInfo> = emptyList()
) {
    companion object {
        fun fromJson(json: String): FfuInspectResult {
            return try {
                val obj = JSONObject(json)
                if (!obj.optBoolean("ok", false)) {
                    return FfuInspectResult(
                        ok = false,
                        error = obj.optString("error", "Unknown FFU error")
                    )
                }
                val partArr = obj.optJSONArray("partitions") ?: JSONArray()
                val parts = buildList {
                    for (i in 0 until partArr.length()) {
                        val p = partArr.optJSONObject(i) ?: continue
                        add(
                            FfuPartitionInfo(
                                name = p.optString("name"),
                                fs = p.optString("fs"),
                                sizeBytes = p.optLong("sizeBytes"),
                                firstLba = p.optLong("firstLba"),
                                lastLba = p.optLong("lastLba")
                            )
                        )
                    }
                }
                FfuInspectResult(
                    ok = true,
                    platformId = obj.optString("platformId"),
                    osVersion = obj.optString("osVersion"),
                    storeVersion = obj.optString("storeVersion"),
                    blockSizeBytes = obj.optInt("blockSizeBytes"),
                    chunkSizeBytes = obj.optInt("chunkSizeBytes"),
                    mappedBlockCount = obj.optLong("mappedBlockCount"),
                    partitions = parts
                )
            } catch (e: Exception) {
                FfuInspectResult(ok = false, error = "JSON parse error: ${e.message}")
            }
        }
    }
}

data class PackageDependency(
    val name: String,
    val minVersion: String,
    val publisher: String
)

data class InstalledPackage(
    val displayName: String,
    val packageFamilyName: String,
    val version: String,
    val processorArchitecture: String,
    val executable: String,
    val dependencies: List<PackageDependency>,
    val installPath: String
)

data class StoreRepository(
    val name: String,
    val url: String,
    val description: String,
    val enabled: Boolean = true
)
