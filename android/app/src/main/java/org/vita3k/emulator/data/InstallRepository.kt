package org.vita3k.emulator.data

import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import org.vita3k.emulator.NativeLib

internal object InstallRepository {

    suspend fun installFirmware(path: String, onProgress: (Int, String) -> Unit): String =
        withContext(Dispatchers.IO) {
            NativeLib.installFirmware(path, progressCallback(onProgress))
        }

    suspend fun installPkg(path: String, zrif: String = "", onProgress: (Int, String) -> Unit): Boolean =
        withContext(Dispatchers.IO) {
            NativeLib.installPkg(path, zrif, progressCallback(onProgress))
        }

    suspend fun installArchive(path: String, forceReinstall: Boolean, onProgress: (Int, String) -> Unit): Boolean =
        withContext(Dispatchers.IO) {
            NativeLib.installArchive(path, progressCallback(onProgress), forceReinstall)
        }

    suspend fun installContents(path: String, onProgress: (Int, String) -> Unit): Int =
        withContext(Dispatchers.IO) {
            NativeLib.installContents(path, progressCallback(onProgress))
        }

    /** True when the archive is a Vitamin dump, which VitaLegacy cannot run. */
    fun isVitaminDump(path: String): Boolean {
        fun isSteroid(name: String) = name.endsWith("sce_module/steroid.suprx")
        // ZipFile reads the central directory, which is fast, but Android refuses archives with
        // duplicate entries, and Vitamin dumps often hold steroid.suprx twice. Walk the local
        // headers then, which takes longer but only runs once an install has failed.
        val fromDirectory = runCatching {
            java.util.zip.ZipFile(path).use { zip -> zip.entries().asSequence().any { isSteroid(it.name) } }
        }
        fromDirectory.getOrNull()?.let { return it }
        return runCatching {
            java.util.zip.ZipInputStream(java.io.FileInputStream(path).buffered()).use { zip ->
                generateSequence { zip.nextEntry }.any { isSteroid(it.name) }
            }
        }.getOrDefault(false)
    }

    suspend fun copyLicense(path: String): Boolean = withContext(Dispatchers.IO) {
        NativeLib.copyLicense(path)
    }

    suspend fun createLicense(zrif: String): Boolean = withContext(Dispatchers.IO) {
        NativeLib.createLicense(zrif)
    }

    suspend fun findPkgZrif(pkgPath: String): String = withContext(Dispatchers.IO) {
        NativeLib.findPkgZrif(pkgPath)
    }

    suspend fun convertRifToZrif(path: String): String = withContext(Dispatchers.IO) {
        NativeLib.convertRifToZrif(path)
    }

    private fun progressCallback(onProgress: (Int, String) -> Unit) = object : InstallCallback {
        override fun onProgress(percent: Int, status: String) {
            onProgress(percent, status)
        }
    }
}
