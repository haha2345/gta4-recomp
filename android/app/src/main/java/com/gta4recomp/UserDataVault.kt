package com.gta4recomp

import android.content.Context
import android.content.SharedPreferences
import android.content.pm.PackageManager
import android.os.Build
import android.os.Environment
import android.system.ErrnoException
import android.system.Os
import android.system.OsConstants
import android.util.Log
import org.json.JSONArray
import org.json.JSONObject
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream
import java.io.SyncFailedException
import java.security.MessageDigest
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.TimeZone

/**
 * Canonical external userdata vault manager for GTA4-Recomp on Android (Y700 TB323FU).
 *
 * Layout under `<gameDir>/_y700_userdata/`:
 * - `saves/`          (`profile == "player"` canonical single source of truth)
 * - `qa_sandbox/`     (`profile == "qa"` isolated QA root)
 * - `backups/<UTC>/`  (immutable snapshots created by exportSnapshot)
 *
 * Never falls back to `ctx.filesDir` when All-Files-Access is missing, and never deletes
 * legacy files in `ctx.filesDir`.
 */
class UserDataVault {

    data class VaultResult(
        val ok: Boolean,
        val status: String,
        val message: String,
        val rootPath: String = "",
        val filesTotal: Int = 0,
        val bytesTotal: Long = 0L,
        val matched: Int = 0,
        val missing: Int = 0,
        val mismatched: Int = 0,
        val extra: Int = 0,
        val matchRatio: Double = 0.0,
        val backupDir: String = ""
    )

    data class ScannedFile(
        val relPath: String,
        val size: Long,
        val sha256: String,
        val mtimeSec: Long
    )

    companion object {
        const val TAG = "GTA4Vault"
        const val LOG_PREFIX = "[USERDATA_VAULT]"
        const val SCHEMA = "gta4.userdata_vault.v1"

        const val VAULT_BASE_DIR_NAME = "_y700_userdata"
        const val SAVES_DIR_NAME = "saves"
        const val QA_SANDBOX_DIR_NAME = "qa_sandbox"
        const val BACKUPS_DIR_NAME = "backups"

        const val GTA4_DOCS_DIR = "gta4_docs"
        const val GTA4_WRITABLE_DIR = "gta4_writable"
        const val TOUCH_PROFILES_DIR = "touch_profiles"
        const val PREFS_FILE_NAME = "launcher_prefs.json"
        const val MANIFEST_FILE_NAME = "VAULT_MANIFEST.json"
        const val VERIFY_LAST_FILE_NAME = "VAULT_VERIFY_LAST.json"
        const val MIGRATED_MARKER_NAME = ".vault_migrated_v1"
        const val LEGACY_PREFS_NAME = "gta4_recomp_rp6_prefs"
        const val Y700_PREFS_NAME = "gta4_recomp_y700_prefs"
        const val ALSOFT_CONF_FILE_NAME = "alsoft_y700.conf"
        private const val PREFS_TYPES_KEY = "__types__"
        private const val PREFS_MIGRATED_MARKER_KEY = "__migrated_from_legacy_rp6_prefs_v1"

        private val TRANSIENT_VAULT_FILE_REGEX =
            Regex("""(?:\.tmp(?:\.\d+)?|\.bak(?:$|[._-].*|\d+))$""", RegexOption.IGNORE_CASE)
        private val ALSOFT_CONF_FILE_REGEX =
            Regex("""^alsoft.*\.conf$""", RegexOption.IGNORE_CASE)

        const val PROFILE_PLAYER = "player"
        const val PROFILE_QA = "qa"

        private val IGNORED_TOP_FILES = setOf(
            MANIFEST_FILE_NAME,
            VERIFY_LAST_FILE_NAME
        )

        @Volatile
        private var activeRoot: File? = null

        fun getActiveRoot(): File? = activeRoot

        fun setActiveRoot(dir: File?) {
            activeRoot = dir
            Log.i(TAG, "$LOG_PREFIX ACTIVE_ROOT=${dir?.absolutePath ?: "<unset>"}")
        }

        fun normalizeProfile(raw: String?): String =
            if (raw?.trim()?.lowercase(Locale.ROOT) == PROFILE_QA) PROFILE_QA else PROFILE_PLAYER

        fun vaultBaseDir(gameDir: String): File = File(gameDir, VAULT_BASE_DIR_NAME)

        fun rootForProfile(gameDir: String, profile: String): File {
            val base = vaultBaseDir(gameDir)
            val sub = if (normalizeProfile(profile) == PROFILE_QA) QA_SANDBOX_DIR_NAME else SAVES_DIR_NAME
            return File(base, sub)
        }

        fun backupsDir(gameDir: String): File = File(vaultBaseDir(gameDir), BACKUPS_DIR_NAME)

        fun resolveTouchProfilesDirOrNull(ctx: Context): File? {
            val root = activeRoot ?: run {
                Log.w(TAG, "$LOG_PREFIX BLOCKED_NO_ALL_FILES_ACCESS resolveTouchProfilesDir called with unset activeRoot")
                return null
            }
            val dir = File(root, TOUCH_PROFILES_DIR)
            if (!dir.exists()) {
                dir.mkdirs()
            }
            return dir
        }

        fun resolveTouchProfilesDir(ctx: Context): File {
            return resolveTouchProfilesDirOrNull(ctx)
                ?: throw IllegalStateException("$LOG_PREFIX BLOCKED_NO_ALL_FILES_ACCESS: activeRoot unset for touch_profiles")
        }

        fun needsAllFilesAccess(path: String): Boolean {
            if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R) return false
            if (Environment.isExternalStorageManager()) return false
            return path.startsWith("/storage/") || path.startsWith("/sdcard")
        }

        fun hasAllFilesAccess(gameDir: String): Boolean {
            if (!needsAllFilesAccess(gameDir)) return true
            Log.e(TAG, "$LOG_PREFIX BLOCKED_NO_ALL_FILES_ACCESS gameDir=$gameDir")
            return false
        }

        fun isAlsoftConfFileName(name: String): Boolean =
            ALSOFT_CONF_FILE_REGEX.matches(name)

        fun isIgnoredVaultFile(relPath: String): Boolean {
            val norm = relPath.replace('\\', '/')
            if (norm in IGNORED_TOP_FILES) return true
            val name = norm.substringAfterLast('/')
            if (name in IGNORED_TOP_FILES) return true
            if (isAlsoftConfFileName(name)) return true
            return TRANSIENT_VAULT_FILE_REGEX.containsMatchIn(name)
        }

        private fun isSafeRelPath(relPath: String): Boolean {
            if (relPath.isEmpty() || relPath.startsWith("/") || relPath.startsWith("\\")) return false
            if (relPath.contains('\u0000') || relPath.contains('\\')) return false
            val parts = relPath.split('/')
            return parts.none { it.isEmpty() || it == "." || it == ".." }
        }

        private fun utcTimestamp(compact: Boolean): String {
            val pattern = if (compact) "yyyyMMdd'T'HHmmss'Z'" else "yyyy-MM-dd'T'HH:mm:ss'Z'"
            return SimpleDateFormat(pattern, Locale.US).apply {
                timeZone = TimeZone.getTimeZone("UTC")
            }.format(Date())
        }

        private fun isFuseFsyncBenign(err: Throwable): Boolean {
            var cur: Throwable? = err
            while (cur != null) {
                if (cur is SyncFailedException) return true
                if (cur is ErrnoException) {
                    val e = cur.errno
                    if (e == OsConstants.EINVAL ||
                        e == OsConstants.EBADF ||
                        e == OsConstants.EROFS ||
                        e == OsConstants.ENOTSUP ||
                        e == OsConstants.EOPNOTSUPP
                    ) {
                        return true
                    }
                }
                val msg = cur.message ?: ""
                if (msg.contains("EINVAL", ignoreCase = true) ||
                    msg.contains("Invalid argument", ignoreCase = true) ||
                    msg.contains("fsync failed", ignoreCase = true)
                ) {
                    return true
                }
                cur = cur.cause
            }
            return false
        }

        fun fsyncDirBestEffort(dir: File?) {
            if (dir == null || !dir.isDirectory) return
            var fd: java.io.FileDescriptor? = null
            try {
                fd = Os.open(dir.absolutePath, OsConstants.O_RDONLY, 0)
                Os.fsync(fd)
            } catch (e: Throwable) {
                if (!isFuseFsyncBenign(e)) {
                    Log.w(TAG, "$LOG_PREFIX dir fsync warning on ${dir.absolutePath}: ${e.message}")
                }
            } finally {
                if (fd != null) {
                    try { Os.close(fd) } catch (_: Throwable) {}
                }
            }
        }

        fun atomicWriteBytes(dst: File, data: ByteArray): Boolean {
            val parent = dst.parentFile ?: return false
            if (!parent.exists() && !parent.mkdirs() && !parent.isDirectory) return false
            val tmp = File(parent, "${dst.name}.tmp")
            return try {
                FileOutputStream(tmp).use { fos ->
                    fos.write(data)
                    fos.flush()
                    try {
                        fos.fd.sync()
                    } catch (e: Throwable) {
                        if (!isFuseFsyncBenign(e)) throw e
                    }
                }
                if (!tmp.renameTo(dst)) {
                    FileOutputStream(dst).use { out ->
                        FileInputStream(tmp).use { inp -> inp.copyTo(out) }
                        out.flush()
                        try {
                            out.fd.sync()
                        } catch (e: Throwable) {
                            if (!isFuseFsyncBenign(e)) throw e
                        }
                    }
                    tmp.delete()
                }
                fsyncDirBestEffort(parent)
                true
            } catch (e: Throwable) {
                tmp.delete()
                Log.e(TAG, "$LOG_PREFIX atomicWriteBytes failed for ${dst.absolutePath}: ${e.message}")
                false
            }
        }

        fun atomicWriteText(dst: File, text: String): Boolean =
            atomicWriteBytes(dst, text.toByteArray(Charsets.UTF_8))

        fun atomicCopyFile(src: File, dst: File): Boolean {
            val parent = dst.parentFile ?: return false
            if (!parent.exists() && !parent.mkdirs() && !parent.isDirectory) return false
            val tmp = File(parent, "${dst.name}.tmp")
            return try {
                FileInputStream(src).use { inp ->
                    FileOutputStream(tmp).use { out ->
                        inp.copyTo(out, bufferSize = 65536)
                        out.flush()
                        try {
                            out.fd.sync()
                        } catch (e: Throwable) {
                            if (!isFuseFsyncBenign(e)) throw e
                        }
                    }
                }
                if (!tmp.renameTo(dst)) {
                    FileInputStream(tmp).use { inp ->
                        FileOutputStream(dst).use { out ->
                            inp.copyTo(out, bufferSize = 65536)
                            out.flush()
                            try {
                                out.fd.sync()
                            } catch (e: Throwable) {
                                if (!isFuseFsyncBenign(e)) throw e
                            }
                        }
                    }
                    tmp.delete()
                }
                val srcMtime = src.lastModified()
                if (srcMtime > 0L) {
                    dst.setLastModified(srcMtime)
                }
                fsyncDirBestEffort(parent)
                true
            } catch (e: Throwable) {
                tmp.delete()
                Log.e(TAG, "$LOG_PREFIX atomicCopyFile failed ${src.absolutePath} -> ${dst.absolutePath}: ${e.message}")
                false
            }
        }

        fun sha256File(file: File): String {
            val md = MessageDigest.getInstance("SHA-256")
            FileInputStream(file).use { inp ->
                val buf = ByteArray(65536)
                while (true) {
                    val n = inp.read(buf)
                    if (n <= 0) break
                    md.update(buf, 0, n)
                }
            }
            return bytesToLowerHex(md.digest())
        }

        private fun bytesToLowerHex(bytes: ByteArray): String {
            val hex = CharArray(bytes.size * 2)
            val alphabet = "0123456789abcdef"
            for (i in bytes.indices) {
                val v = bytes[i].toInt() and 0xFF
                hex[i * 2] = alphabet[v ushr 4]
                hex[i * 2 + 1] = alphabet[v and 0x0F]
            }
            return String(hex)
        }

        @Suppress("DEPRECATION")
        fun getSigningCertSha256(ctx: Context): String {
            return try {
                val pm = ctx.packageManager
                val pkgInfo = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
                    pm.getPackageInfo(ctx.packageName, PackageManager.GET_SIGNING_CERTIFICATES)
                } else {
                    pm.getPackageInfo(ctx.packageName, PackageManager.GET_SIGNATURES)
                }
                val sigBytes: ByteArray? = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
                    val si = pkgInfo.signingInfo
                    if (si == null) {
                        null
                    } else if (si.hasMultipleSigners()) {
                        si.apkContentsSigners.firstOrNull()?.toByteArray()
                    } else {
                        si.signingCertificateHistory.lastOrNull()?.toByteArray()
                    }
                } else {
                    pkgInfo.signatures?.firstOrNull()?.toByteArray()
                }
                if (sigBytes == null || sigBytes.isEmpty()) {
                    ""
                } else {
                    bytesToLowerHex(MessageDigest.getInstance("SHA-256").digest(sigBytes))
                }
            } catch (e: Throwable) {
                Log.w(TAG, "$LOG_PREFIX Failed to read signing cert SHA-256: ${e.message}")
                ""
            }
        }

        private fun buildInventoryUnmigrated(): JSONArray = JSONArray().apply {
            put(JSONObject().apply {
                put("path", "cacheDir")
                put("reason", "recreatable_shader_pso_cache_uuid_versioned_in_phase_d")
            })
            put(JSONObject().apply {
                put("path", "filesDir/assets")
                put("reason", "recreatable_baked_apk_assets")
            })
            put(JSONObject().apply {
                put("path", "filesDir/$ALSOFT_CONF_FILE_NAME")
                put("reason", "recreatable_per_launch_openal_config")
            })
            put(JSONObject().apply {
                put("path", "pgo")
                put("reason", "instrumentation_only_profraw")
            })
        }

        /**
         * Resolves `alsoft_y700.conf` under `filesDir`, gracefully tolerating and migrating
         * any legacy `alsoft*.conf` file if `alsoft_y700.conf` does not yet exist.
         */
        fun resolveAlsoftConfFile(filesDir: File): File {
            if (!filesDir.exists()) filesDir.mkdirs()
            val canonical = File(filesDir, ALSOFT_CONF_FILE_NAME)
            if (canonical.isFile && canonical.length() > 0L) {
                return canonical
            }
            val legacy = filesDir.listFiles()?.firstOrNull { f ->
                f.isFile && f.name != ALSOFT_CONF_FILE_NAME && isAlsoftConfFileName(f.name) && f.length() > 0L
            }
            if (legacy != null) {
                atomicCopyFile(legacy, canonical)
            }
            return canonical
        }

        fun writeAlsoftConf(filesDir: File, content: String): File? {
            if (!filesDir.exists() && !filesDir.mkdirs() && !filesDir.isDirectory) return null
            val dst = File(filesDir, ALSOFT_CONF_FILE_NAME)
            return if (atomicWriteText(dst, content)) dst else null
        }

        fun readAlsoftConf(filesDir: File): String? {
            val f = resolveAlsoftConfFile(filesDir)
            if (!f.isFile) return null
            return try {
                f.readText(Charsets.UTF_8)
            } catch (_: Throwable) {
                null
            }
        }

        /**
         * Top-of-`onCreate()` SharedPreferences migration from `gta4_recomp_rp6_prefs` to
         * `gta4_recomp_y700_prefs`. Synchronously copies all typed keys (`String`, `Int`, `Long`,
         * `Float`, `Boolean`, `Set<String>`), records migration completion idempotently, leaves
         * legacy prefs untouched as backup, and commits via `.commit()` (zero key loss).
         */
        fun migrateLegacyRp6PrefsIfNeeded(context: Context): SharedPreferences {
            val targetPrefs = context.getSharedPreferences(Y700_PREFS_NAME, Context.MODE_PRIVATE)
            if (targetPrefs.getBoolean(PREFS_MIGRATED_MARKER_KEY, false)) {
                Log.i(
                    TAG,
                    "$LOG_PREFIX PREFS_MIGRATE_Y700 ok=true already_migrated=true keys=${targetPrefs.all.size}"
                )
                return targetPrefs
            }
            val legacyPrefs = context.getSharedPreferences(LEGACY_PREFS_NAME, Context.MODE_PRIVATE)
            val legacyAll = legacyPrefs.all
            val editor = targetPrefs.edit()
            var migratedCount = 0
            for ((key, value) in legacyAll) {
                if (key.isNullOrEmpty() || value == null || key == PREFS_MIGRATED_MARKER_KEY) continue
                if (targetPrefs.contains(key)) continue
                when (value) {
                    is String -> {
                        editor.putString(key, value)
                        migratedCount++
                    }
                    is Int -> {
                        editor.putInt(key, value)
                        migratedCount++
                    }
                    is Long -> {
                        editor.putLong(key, value)
                        migratedCount++
                    }
                    is Float -> {
                        editor.putFloat(key, value)
                        migratedCount++
                    }
                    is Boolean -> {
                        editor.putBoolean(key, value)
                        migratedCount++
                    }
                    is Set<*> -> {
                        val strSet = LinkedHashSet<String>()
                        for (item in value) {
                            if (item is String) strSet.add(item)
                        }
                        editor.putStringSet(key, strSet)
                        migratedCount++
                    }
                }
            }
            editor.putBoolean(PREFS_MIGRATED_MARKER_KEY, true)
            val committed = editor.commit()
            Log.i(
                TAG,
                "$LOG_PREFIX PREFS_MIGRATE_Y700 ok=$committed migrated_keys=$migratedCount legacy_keys=${legacyAll.size} legacy_preserved=true"
            )
            return targetPrefs
        }

        private fun collectRegularFiles(root: File, ignoreVaultMeta: Boolean): List<File> {
            val out = mutableListOf<File>()
            if (!root.isDirectory) return out
            fun walk(dir: File) {
                val children = dir.listFiles() ?: return
                for (child in children) {
                    if (child.isDirectory) {
                        walk(child)
                    } else if (child.isFile) {
                        val rel = child.relativeTo(root).path.replace('\\', '/')
                        if (ignoreVaultMeta && isIgnoredVaultFile(rel)) continue
                        if (!isSafeRelPath(rel)) continue
                        out.add(child)
                    }
                }
            }
            walk(root)
            out.sortBy { it.relativeTo(root).path.replace('\\', '/') }
            return out
        }

        private fun hasLegacyData(ctx: Context, prefsName: String): Boolean {
            for (sub in arrayOf(GTA4_DOCS_DIR, GTA4_WRITABLE_DIR, TOUCH_PROFILES_DIR)) {
                val dir = File(ctx.filesDir, sub)
                if (dir.isDirectory && collectRegularFiles(dir, ignoreVaultMeta = false).isNotEmpty()) {
                    return true
                }
            }
            val prefs = ctx.getSharedPreferences(prefsName, Context.MODE_PRIVATE)
            if (prefs.all.keys.any { it != PREFS_MIGRATED_MARKER_KEY && it != PREFS_TYPES_KEY }) {
                return true
            }
            if (prefsName != LEGACY_PREFS_NAME) {
                val legacy = ctx.getSharedPreferences(LEGACY_PREFS_NAME, Context.MODE_PRIVATE)
                if (legacy.all.keys.any { it != PREFS_MIGRATED_MARKER_KEY && it != PREFS_TYPES_KEY }) {
                    return true
                }
            }
            return false
        }

        fun exportPrefsToVault(
            ctx: Context,
            prefsName: String,
            vaultRoot: File,
            currentGameDir: String
        ): Boolean {
            return try {
                val prefs = ctx.getSharedPreferences(prefsName, Context.MODE_PRIVATE)
                val all = prefs.all
                val obj = JSONObject()
                val types = JSONObject()
                for ((k, v) in all) {
                    if (v == null || k == PREFS_TYPES_KEY || k == PREFS_MIGRATED_MARKER_KEY) continue
                    when (v) {
                        is Boolean -> { obj.put(k, v); types.put(k, "boolean") }
                        is Int -> { obj.put(k, v); types.put(k, "int") }
                        is Long -> { obj.put(k, v); types.put(k, "long") }
                        is Float -> { obj.put(k, v.toDouble()); types.put(k, "float") }
                        is String -> { obj.put(k, v); types.put(k, "string") }
                        is Set<*> -> {
                            val arr = JSONArray()
                            for (item in v) {
                                if (item is String) arr.put(item)
                            }
                            obj.put(k, arr)
                            types.put(k, "string_set")
                        }
                    }
                }
                if (currentGameDir.isNotEmpty()) {
                    obj.put("gameDir", currentGameDir)
                    types.put("gameDir", "string")
                }
                obj.put(PREFS_TYPES_KEY, types)
                val dst = File(vaultRoot, PREFS_FILE_NAME)
                atomicWriteText(dst, obj.toString(2))
            } catch (e: Throwable) {
                Log.w(TAG, "$LOG_PREFIX exportPrefsToVault failed: ${e.message}")
                false
            }
        }

        fun restorePrefsIfNeeded(ctx: Context, prefsName: String, vaultRoot: File): Boolean {
            val prefs = ctx.getSharedPreferences(prefsName, Context.MODE_PRIVATE)
            val existingGameDir = prefs.getString("gameDir", "")?.trim().orEmpty()
            if (existingGameDir.isNotEmpty()) {
                return false
            }
            val prefsFile = File(vaultRoot, PREFS_FILE_NAME)
            if (!prefsFile.isFile) {
                return false
            }
            return try {
                val obj = JSONObject(prefsFile.readText(Charsets.UTF_8))
                val types = obj.optJSONObject(PREFS_TYPES_KEY)
                val editor = prefs.edit()
                var restoredCount = 0
                val keys = obj.keys()
                while (keys.hasNext()) {
                    val key = keys.next()
                    if (key == PREFS_TYPES_KEY) continue
                    val value = obj.opt(key) ?: continue
                    val hint = types?.optString(key, "") ?: ""
                    when (hint) {
                        "boolean" -> if (value is Boolean) { editor.putBoolean(key, value); restoredCount++ }
                        "int" -> if (value is Number) { editor.putInt(key, value.toInt()); restoredCount++ }
                        "long" -> if (value is Number) { editor.putLong(key, value.toLong()); restoredCount++ }
                        "float" -> if (value is Number) { editor.putFloat(key, value.toFloat()); restoredCount++ }
                        "string" -> if (value is String) { editor.putString(key, value); restoredCount++ }
                        "string_set" -> if (value is JSONArray) {
                            val strSet = LinkedHashSet<String>()
                            for (idx in 0 until value.length()) {
                                val s = value.optString(idx, null)
                                if (s != null) strSet.add(s)
                            }
                            editor.putStringSet(key, strSet)
                            restoredCount++
                        }
                        else -> when (value) {
                            is Boolean -> { editor.putBoolean(key, value); restoredCount++ }
                            is Int -> { editor.putInt(key, value); restoredCount++ }
                            is Long -> {
                                if (value in Int.MIN_VALUE.toLong()..Int.MAX_VALUE.toLong()) {
                                    editor.putInt(key, value.toInt())
                                } else {
                                    editor.putLong(key, value)
                                }
                                restoredCount++
                            }
                            is Double -> { editor.putFloat(key, value.toFloat()); restoredCount++ }
                            is Float -> { editor.putFloat(key, value); restoredCount++ }
                            is String -> { editor.putString(key, value); restoredCount++ }
                        }
                    }
                }
                val committed = editor.commit()
                Log.i(TAG, "$LOG_PREFIX RESTORE_PREFS ok=$committed entries=$restoredCount from=${prefsFile.absolutePath}")
                committed && restoredCount > 0
            } catch (e: Throwable) {
                Log.e(TAG, "$LOG_PREFIX restorePrefsIfNeeded failed: ${e.message}")
                false
            }
        }

        private fun scanVaultFiles(root: File): List<ScannedFile> {
            val files = collectRegularFiles(root, ignoreVaultMeta = true)
            return files.map { f ->
                val rel = f.relativeTo(root).path.replace('\\', '/')
                ScannedFile(
                    relPath = rel,
                    size = f.length(),
                    sha256 = sha256File(f),
                    mtimeSec = f.lastModified() / 1000L
                )
            }
        }

        private fun buildManifestJson(
            profile: String,
            certSha256: String,
            scanned: List<ScannedFile>
        ): JSONObject {
            var bytesTotal = 0L
            val arr = JSONArray()
            for (sf in scanned) {
                bytesTotal += sf.size
                arr.put(JSONObject().apply {
                    put("rel_path", sf.relPath)
                    put("size", sf.size)
                    put("sha256", sf.sha256)
                    put("mtime", sf.mtimeSec)
                })
            }
            return JSONObject().apply {
                put("schema", SCHEMA)
                put("profile", normalizeProfile(profile))
                put("created_utc", utcTimestamp(compact = false))
                put("source_cert_sha256", certSha256)
                put("files_total", scanned.size)
                put("bytes_total", bytesTotal)
                put("files", arr)
                put("inventory_unmigrated", buildInventoryUnmigrated())
            }
        }

        private fun ensureRootSubdirs(root: File) {
            File(root, GTA4_DOCS_DIR).mkdirs()
            File(root, GTA4_WRITABLE_DIR).mkdirs()
            File(root, TOUCH_PROFILES_DIR).mkdirs()
        }

        fun migrateLegacyIfNeeded(ctx: Context, gameDir: String, prefsName: String): VaultResult {
            if (!hasAllFilesAccess(gameDir)) {
                return VaultResult(
                    ok = false,
                    status = "BLOCKED_NO_ALL_FILES_ACCESS",
                    message = "All-Files-Access permission required for $gameDir"
                )
            }
            val vaultRoot = rootForProfile(gameDir, PROFILE_PLAYER)
            ensureRootSubdirs(vaultRoot)
            val manifestFile = File(vaultRoot, MANIFEST_FILE_NAME)
            val legacyExists = hasLegacyData(ctx, prefsName)

            if (manifestFile.isFile) {
                if (legacyExists) {
                    Log.w(TAG, "$LOG_PREFIX CONFLICT_VAULT_WINS manifest=${manifestFile.absolutePath}")
                    return VaultResult(
                        ok = true,
                        status = "CONFLICT_VAULT_WINS",
                        message = "Vault manifest exists alongside legacy filesDir; vault wins",
                        rootPath = vaultRoot.absolutePath
                    )
                }
                return VaultResult(
                    ok = true,
                    status = "VAULT_OK",
                    message = "Vault already initialized",
                    rootPath = vaultRoot.absolutePath
                )
            }

            if (!legacyExists) {
                return VaultResult(
                    ok = true,
                    status = "VAULT_EMPTY_INIT",
                    message = "Fresh install; initialized empty vault directories",
                    rootPath = vaultRoot.absolutePath
                )
            }

            var copiedCount = 0
            var copiedBytes = 0L
            for (sub in arrayOf(GTA4_DOCS_DIR, GTA4_WRITABLE_DIR, TOUCH_PROFILES_DIR)) {
                val srcRoot = File(ctx.filesDir, sub)
                if (!srcRoot.isDirectory) continue
                val dstSubRoot = File(vaultRoot, sub)
                dstSubRoot.mkdirs()
                val legacyFiles = collectRegularFiles(srcRoot, ignoreVaultMeta = false)
                for (srcFile in legacyFiles) {
                    val relUnderSub = srcFile.relativeTo(srcRoot).path.replace('\\', '/')
                    if (!isSafeRelPath(relUnderSub)) continue
                    val dstFile = File(dstSubRoot, relUnderSub)
                    if (!atomicCopyFile(srcFile, dstFile)) {
                        Log.e(TAG, "$LOG_PREFIX MIGRATE_FAIL copy error $sub/$relUnderSub")
                        return VaultResult(
                            ok = false,
                            status = "MIGRATE_FAIL",
                            message = "Failed to copy legacy file $sub/$relUnderSub",
                            rootPath = vaultRoot.absolutePath
                        )
                    }
                    val srcHash = sha256File(srcFile)
                    val dstHash = sha256File(dstFile)
                    if (srcHash != dstHash || srcFile.length() != dstFile.length()) {
                        Log.e(TAG, "$LOG_PREFIX MIGRATE_FAIL hash mismatch $sub/$relUnderSub")
                        return VaultResult(
                            ok = false,
                            status = "MIGRATE_FAIL",
                            message = "SHA-256 mismatch migrating $sub/$relUnderSub",
                            rootPath = vaultRoot.absolutePath
                        )
                    }
                    copiedCount++
                    copiedBytes += dstFile.length()
                }
            }

            if (!exportPrefsToVault(ctx, prefsName, vaultRoot, gameDir)) {
                Log.w(TAG, "$LOG_PREFIX MIGRATE_WARN failed to export launcher_prefs.json")
            }

            val scanned = scanVaultFiles(vaultRoot)
            val certSha = getSigningCertSha256(ctx)
            val manifest = buildManifestJson(PROFILE_PLAYER, certSha, scanned)
            if (!atomicWriteText(manifestFile, manifest.toString(2))) {
                return VaultResult(
                    ok = false,
                    status = "MIGRATE_FAIL",
                    message = "Failed to write $MANIFEST_FILE_NAME",
                    rootPath = vaultRoot.absolutePath
                )
            }

            val marker = File(ctx.filesDir, MIGRATED_MARKER_NAME)
            try {
                marker.writeText("${utcTimestamp(compact = false)} files=${scanned.size}\n", Charsets.UTF_8)
            } catch (e: Throwable) {
                Log.w(TAG, "$LOG_PREFIX Could not write marker ${marker.name}: ${e.message}")
            }

            Log.i(
                TAG,
                "$LOG_PREFIX MIGRATE_OK copied=$copiedCount bytes=$copiedBytes manifest_files=${scanned.size} legacy_preserved=true"
            )
            return VaultResult(
                ok = true,
                status = "MIGRATE_OK",
                message = "Migrated $copiedCount legacy files to vault (legacy preserved)",
                rootPath = vaultRoot.absolutePath,
                filesTotal = scanned.size,
                bytesTotal = scanned.sumOf { it.size }
            )
        }

        fun exportSnapshot(
            ctx: Context,
            gameDir: String,
            profile: String,
            prefsName: String
        ): VaultResult {
            if (!hasAllFilesAccess(gameDir)) {
                return VaultResult(
                    ok = false,
                    status = "BLOCKED_NO_ALL_FILES_ACCESS",
                    message = "All-Files-Access permission required for $gameDir"
                )
            }
            val normProfile = normalizeProfile(profile)
            val vaultRoot = rootForProfile(gameDir, normProfile)
            ensureRootSubdirs(vaultRoot)

            if (normProfile == PROFILE_PLAYER) {
                val mig = migrateLegacyIfNeeded(ctx, gameDir, prefsName)
                if (!mig.ok) return mig
                exportPrefsToVault(ctx, prefsName, vaultRoot, gameDir)
            }

            val scanned = scanVaultFiles(vaultRoot)
            val certSha = getSigningCertSha256(ctx)
            val manifest = buildManifestJson(normProfile, certSha, scanned)
            val manifestBytes = manifest.toString(2).toByteArray(Charsets.UTF_8)
            val manifestFile = File(vaultRoot, MANIFEST_FILE_NAME)
            if (!atomicWriteBytes(manifestFile, manifestBytes)) {
                Log.e(TAG, "$LOG_PREFIX EXPORT_FAIL could not write $MANIFEST_FILE_NAME")
                return VaultResult(
                    ok = false,
                    status = "EXPORT_FAIL",
                    message = "Failed to write $MANIFEST_FILE_NAME",
                    rootPath = vaultRoot.absolutePath
                )
            }

            var backupPath = ""
            if (normProfile == PROFILE_PLAYER) {
                val snapDir = File(backupsDir(gameDir), utcTimestamp(compact = true))
                snapDir.mkdirs()
                var backupOk = atomicWriteBytes(File(snapDir, MANIFEST_FILE_NAME), manifestBytes)
                for (sf in scanned) {
                    if (!backupOk) break
                    val src = File(vaultRoot, sf.relPath)
                    val dst = File(snapDir, sf.relPath)
                    backupOk = atomicCopyFile(src, dst)
                }
                if (backupOk) {
                    backupPath = snapDir.absolutePath
                } else {
                    Log.w(TAG, "$LOG_PREFIX BACKUP_WARN immutable snapshot copy incomplete: ${snapDir.absolutePath}")
                }
            }

            val totalBytes = scanned.sumOf { it.size }
            Log.i(
                TAG,
                "$LOG_PREFIX EXPORT_OK profile=$normProfile files=${scanned.size} bytes=$totalBytes backup=${backupPath.ifEmpty { "none" }}"
            )
            return VaultResult(
                ok = true,
                status = "EXPORT_OK",
                message = "Exported ${scanned.size} files ($totalBytes bytes)",
                rootPath = vaultRoot.absolutePath,
                filesTotal = scanned.size,
                bytesTotal = totalBytes,
                backupDir = backupPath
            )
        }

        fun verify(ctx: Context, gameDir: String, profile: String): VaultResult {
            if (!hasAllFilesAccess(gameDir)) {
                return VaultResult(
                    ok = false,
                    status = "BLOCKED_NO_ALL_FILES_ACCESS",
                    message = "All-Files-Access permission required for $gameDir"
                )
            }
            val normProfile = normalizeProfile(profile)
            val vaultRoot = rootForProfile(gameDir, normProfile)
            val manifestFile = File(vaultRoot, MANIFEST_FILE_NAME)
            val certSha = getSigningCertSha256(ctx)
            if (!manifestFile.isFile) {
                Log.e(TAG, "$LOG_PREFIX VERIFY_FAIL profile=$normProfile missing=$MANIFEST_FILE_NAME")
                return VaultResult(
                    ok = false,
                    status = "VERIFY_FAIL",
                    message = "Missing $MANIFEST_FILE_NAME under ${vaultRoot.absolutePath}",
                    rootPath = vaultRoot.absolutePath
                )
            }

            return try {
                val manifest = JSONObject(manifestFile.readText(Charsets.UTF_8))
                val schema = manifest.optString("schema", "")
                if (schema != SCHEMA) {
                    Log.e(TAG, "$LOG_PREFIX VERIFY_FAIL profile=$normProfile bad_schema=$schema")
                    return VaultResult(
                        ok = false,
                        status = "VERIFY_FAIL",
                        message = "Unexpected manifest schema: $schema",
                        rootPath = vaultRoot.absolutePath
                    )
                }
                val arr = manifest.optJSONArray("files") ?: JSONArray()
                val expectedPaths = HashSet<String>()
                var matched = 0
                var missing = 0
                var mismatched = 0

                for (i in 0 until arr.length()) {
                    val entry = arr.getJSONObject(i)
                    val rel = entry.getString("rel_path")
                    if (!isSafeRelPath(rel)) {
                        mismatched++
                        continue
                    }
                    expectedPaths.add(rel)
                    val expSize = entry.getLong("size")
                    val expSha = entry.getString("sha256").lowercase(Locale.ROOT)
                    val actualFile = File(vaultRoot, rel)
                    if (!actualFile.isFile) {
                        missing++
                    } else if (actualFile.length() != expSize || sha256File(actualFile) != expSha) {
                        mismatched++
                    } else {
                        matched++
                    }
                }

                val actualFiles = collectRegularFiles(vaultRoot, ignoreVaultMeta = true)
                var extra = 0
                for (f in actualFiles) {
                    val rel = f.relativeTo(vaultRoot).path.replace('\\', '/')
                    if (rel !in expectedPaths) {
                        extra++
                    }
                }

                val filesTotal = arr.length()
                val matchRatio = if (filesTotal == 0) {
                    if (extra == 0) 1.0 else 0.0
                } else {
                    matched.toDouble() / filesTotal.toDouble()
                }
                val pass = (missing == 0 && mismatched == 0 && extra == 0)

                val report = JSONObject().apply {
                    put("schema", SCHEMA)
                    put("profile", normProfile)
                    put("verified_utc", utcTimestamp(compact = false))
                    put("cert_sha256", certSha)
                    put("files_total", filesTotal)
                    put("matched", matched)
                    put("missing", missing)
                    put("mismatched", mismatched)
                    put("extra", extra)
                    put("match_ratio", matchRatio)
                    put("pass", pass)
                }
                atomicWriteText(File(vaultRoot, VERIFY_LAST_FILE_NAME), report.toString(2))

                if (pass) {
                    Log.i(
                        TAG,
                        "$LOG_PREFIX VERIFY_OK profile=$normProfile total=$filesTotal matched=$matched missing=$missing mismatched=$mismatched extra=$extra"
                    )
                    VaultResult(
                        ok = true,
                        status = "VERIFY_OK",
                        message = "Verified $matched/$filesTotal files",
                        rootPath = vaultRoot.absolutePath,
                        filesTotal = filesTotal,
                        matched = matched,
                        missing = missing,
                        mismatched = mismatched,
                        extra = extra,
                        matchRatio = matchRatio
                    )
                } else {
                    Log.e(
                        TAG,
                        "$LOG_PREFIX VERIFY_FAIL profile=$normProfile total=$filesTotal matched=$matched missing=$missing mismatched=$mismatched extra=$extra"
                    )
                    VaultResult(
                        ok = false,
                        status = "VERIFY_FAIL",
                        message = "Verification failed: matched=$matched/$filesTotal missing=$missing mismatched=$mismatched extra=$extra",
                        rootPath = vaultRoot.absolutePath,
                        filesTotal = filesTotal,
                        matched = matched,
                        missing = missing,
                        mismatched = mismatched,
                        extra = extra,
                        matchRatio = matchRatio
                    )
                }
            } catch (e: Throwable) {
                Log.e(TAG, "$LOG_PREFIX VERIFY_FAIL profile=$normProfile error=${e.message}")
                VaultResult(
                    ok = false,
                    status = "VERIFY_FAIL",
                    message = "Verification error: ${e.message}",
                    rootPath = vaultRoot.absolutePath
                )
            }
        }

        fun importFromDir(srcDir: File, dstVaultRoot: File): VaultResult {
            val manifestFile = File(srcDir, MANIFEST_FILE_NAME)
            if (!manifestFile.isFile) {
                Log.e(TAG, "$LOG_PREFIX IMPORT_FAIL missing $MANIFEST_FILE_NAME in ${srcDir.absolutePath}")
                return VaultResult(
                    ok = false,
                    status = "IMPORT_FAIL",
                    message = "Missing $MANIFEST_FILE_NAME in ${srcDir.absolutePath}",
                    rootPath = dstVaultRoot.absolutePath
                )
            }
            return try {
                val manifest = JSONObject(manifestFile.readText(Charsets.UTF_8))
                if (manifest.optString("schema", "") != SCHEMA) {
                    return VaultResult(
                        ok = false,
                        status = "IMPORT_FAIL",
                        message = "Invalid manifest schema in ${srcDir.absolutePath}",
                        rootPath = dstVaultRoot.absolutePath
                    )
                }
                ensureRootSubdirs(dstVaultRoot)
                val arr = manifest.optJSONArray("files") ?: JSONArray()
                var matched = 0
                var totalBytes = 0L
                for (i in 0 until arr.length()) {
                    val entry = arr.getJSONObject(i)
                    val rel = entry.getString("rel_path")
                    if (!isSafeRelPath(rel)) {
                        return VaultResult(
                            ok = false,
                            status = "IMPORT_FAIL",
                            message = "Unsafe relative path in manifest: $rel",
                            rootPath = dstVaultRoot.absolutePath
                        )
                    }
                    val srcFile = File(srcDir, rel)
                    if (!srcFile.isFile) {
                        return VaultResult(
                            ok = false,
                            status = "IMPORT_FAIL",
                            message = "Missing source file: $rel",
                            rootPath = dstVaultRoot.absolutePath
                        )
                    }
                    val dstFile = File(dstVaultRoot, rel)
                    if (!atomicCopyFile(srcFile, dstFile)) {
                        return VaultResult(
                            ok = false,
                            status = "IMPORT_FAIL",
                            message = "Copy failed for $rel",
                            rootPath = dstVaultRoot.absolutePath
                        )
                    }
                    val expSize = entry.getLong("size")
                    val expSha = entry.getString("sha256").lowercase(Locale.ROOT)
                    if (dstFile.length() != expSize || sha256File(dstFile) != expSha) {
                        return VaultResult(
                            ok = false,
                            status = "IMPORT_FAIL",
                            message = "Hash/size mismatch after importing $rel",
                            rootPath = dstVaultRoot.absolutePath
                        )
                    }
                    matched++
                    totalBytes += expSize
                }
                if (!atomicWriteText(File(dstVaultRoot, MANIFEST_FILE_NAME), manifest.toString(2))) {
                    return VaultResult(
                        ok = false,
                        status = "IMPORT_FAIL",
                        message = "Failed to write destination $MANIFEST_FILE_NAME",
                        rootPath = dstVaultRoot.absolutePath
                    )
                }
                Log.i(TAG, "$LOG_PREFIX IMPORT_OK files=$matched bytes=$totalBytes dst=${dstVaultRoot.absolutePath}")
                VaultResult(
                    ok = true,
                    status = "IMPORT_OK",
                    message = "Imported $matched files ($totalBytes bytes)",
                    rootPath = dstVaultRoot.absolutePath,
                    filesTotal = arr.length(),
                    bytesTotal = totalBytes,
                    matched = matched,
                    matchRatio = 1.0
                )
            } catch (e: Throwable) {
                Log.e(TAG, "$LOG_PREFIX IMPORT_FAIL error=${e.message}")
                VaultResult(
                    ok = false,
                    status = "IMPORT_FAIL",
                    message = "Import error: ${e.message}",
                    rootPath = dstVaultRoot.absolutePath
                )
            }
        }
    }
}
