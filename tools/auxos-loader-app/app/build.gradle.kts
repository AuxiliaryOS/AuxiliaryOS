// SPDX-License-Identifier: GPL-2.0
import groovy.json.JsonOutput
import java.security.MessageDigest
import java.security.cert.CertificateFactory
import java.security.cert.X509Certificate
import org.gradle.api.DefaultTask
import org.gradle.api.GradleException
import org.gradle.api.file.ConfigurableFileCollection
import org.gradle.api.file.DirectoryProperty
import org.gradle.api.file.RegularFileProperty
import org.gradle.api.provider.ListProperty
import org.gradle.api.tasks.CacheableTask
import org.gradle.api.tasks.InputFile
import org.gradle.api.tasks.InputFiles
import org.gradle.api.tasks.Internal
import org.gradle.api.tasks.OutputDirectory
import org.gradle.api.tasks.PathSensitive
import org.gradle.api.tasks.PathSensitivity
import org.gradle.api.tasks.TaskAction

plugins {
    alias(libs.plugins.android.application)
}

abstract class GenerateAssetManifestTask : DefaultTask() {
    @get:InputFiles
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val assetFiles: ConfigurableFileCollection

    @get:Internal
    abstract val assetDirectory: DirectoryProperty

    @get:OutputDirectory
    abstract val outputDirectory: DirectoryProperty

    @TaskAction
    fun generate() {
        val root = assetDirectory.get().asFile
        fun sha256(input: java.io.InputStream): String {
            val digest = MessageDigest.getInstance("SHA-256")
            input.buffered().use { stream ->
                val buffer = ByteArray(64 * 1024)
                while (true) {
                    val count = stream.read(buffer)
                    if (count < 0) break
                    digest.update(buffer, 0, count)
                }
            }
            return digest.digest().joinToString("") { byte -> "%02x".format(byte) }
        }

        val rows = assetFiles.files.filter { it.isFile }
            .sortedBy { it.relativeTo(root).invariantSeparatorsPath }
            .map { file ->
                val hash = file.inputStream().use(::sha256)
                val path = file.relativeTo(root).invariantSeparatorsPath
                val src = if (path.startsWith("modules/")) {
                    Regex("srcversion=([A-Fa-f0-9]+)")
                        .find(String(file.readBytes(), Charsets.ISO_8859_1))?.groupValues?.get(1)
                        ?: throw GradleException("$path has no srcversion metadata")
                } else "-"
                val rowsForFile = mutableListOf("$path $hash $src")
                if (path == "builtin/kernel.zst") {
                    val process = ProcessBuilder("zstd", "-q", "-d", "-c", file.absolutePath).start()
                    val decodedHash = process.inputStream.use(::sha256)
                    if (process.waitFor() != 0) throw GradleException("zstd could not unpack $path")
                    rowsForFile += "builtin/kernel $decodedHash -"
                }
                rowsForFile
            }
        val output = outputDirectory.get().asFile
        output.mkdirs()
        File(output, "asset-manifest.txt")
            .writeText(rows.flatten().joinToString("\n", postfix = if (rows.isEmpty()) "" else "\n"))
    }
}

/**
 * Puts packs of Windows drivers into the assets, for the disks the app makes. A pack is a folder with a folder
 * for each driver, with one INF in it, and with the certificates in certificates/. Whatever is wrong with a
 * pack has to come out here: on the tablet it would be a Windows that does not start.
 */
@CacheableTask // compressing them takes minutes
abstract class PackWindowsDriversTask : DefaultTask() {
    @get:InputFiles
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val packFiles: ConfigurableFileCollection

    @get:Internal
    abstract val packDirectories: ListProperty<File>

    @get:InputFile
    @get:PathSensitive(PathSensitivity.NONE)
    abstract val skipList: RegularFileProperty

    /** Drivers that are in a folder of their own of the assets. */
    @get:Input
    abstract val elsewhere: SetProperty<String>

    /** The folder of the assets that they come into. */
    @get:Input
    abstract val assetFolder: Property<String>

    /** Whether they work only with each other's version; wintool refuses to mix them then. */
    @get:Input
    abstract val oneVersion: Property<Boolean>

    @get:OutputDirectory
    abstract val outputDirectory: DirectoryProperty

    private fun infText(inf: File): String {
        val bytes = inf.readBytes()
        val wide = bytes.size > 1 && (bytes[0] == 0xFF.toByte() && bytes[1] == 0xFE.toByte() || bytes[1] == 0.toByte())
        return String(bytes, if (wide) Charsets.UTF_16LE else Charsets.UTF_8).removePrefix("\uFEFF")
    }

    /** What SHA256SUMS of the pack says, which then has to name every file. Null without one. */
    private fun sums(pack: File): Map<String, String>? = File(pack, "SHA256SUMS").takeIf { it.isFile }?.readLines()
        ?.filter { it.isNotBlank() }
        ?.associate { it.substring(64).trimStart(' ', '*').removePrefix("./") to it.substring(0, 64).lowercase() }

    private fun checked(pack: File, file: File, sums: Map<String, String>?): ByteArray {
        val name = file.relativeTo(pack).invariantSeparatorsPath
        val bytes = file.readBytes()
        val hash = MessageDigest.getInstance("SHA-256").digest(bytes).joinToString("") { "%02x".format(it) }
        if (sums != null && sums[name] != hash)
            throw GradleException("$file ${if (name in sums) "is not the one" else "is missing"} in SHA256SUMS")
        return bytes
    }

    /** What a program is for; 0 when it is none. */
    private fun machine(file: ByteArray): Int {
        fun two(at: Int) = if (at in 0..file.size - 2) file[at].toInt() and 0xFF or (file[at + 1].toInt() and 0xFF shl 8) else 0
        return if (two(0) == 0x5A4D) two((two(60) or (two(62) shl 16)) + 4) else 0
    }

    /** Of a plain file. The same files make the same archive, whoever builds it and when. */
    private fun tarHeader(name: String, size: Int): ByteArray {
        val header = ByteArray(512)
        fun put(at: Int, text: String) = text.toByteArray().copyInto(header, at)
        if (name.toByteArray().size > 100) throw GradleException("$name: too long a name")
        put(0, name)
        put(100, "0000644\u00000000000\u00000000000\u0000%011o\u000000000000000\u0000".format(size))
        put(148, "        0") // the sum counts itself as spaces, 0 is a file
        put(257, "ustar\u000000")
        put(148, "%06o\u0000 ".format(header.sumOf { it.toInt() and 0xFF }))
        return header
    }

    @TaskAction
    fun pack() {
        val skip = skipList.get().asFile.readLines().map { it.trim() }.filter { it.isNotEmpty() && !it.startsWith("#") }
            .associate { it.substringBefore(' ') to it.substringAfter(' ', "").trim() } +
            elsewhere.get().associateWith { "it is packed by itself" }
        val drivers = mutableListOf<Map<String, Any>>()
        val certificates = mutableListOf<Map<String, Any>>()
        val files = sortedMapOf<String, ByteArray>()
        for (pack in packDirectories.get()) {
            if (!pack.isDirectory) throw GradleException("windows drivers: there is no folder $pack")
            val sums = sums(pack)
            sums?.keys?.firstOrNull { !File(pack, it).isFile }?.let { throw GradleException("$pack has no $it") }
            // The INFs of earlier packs that a driver takes the place of: "folder<tab>old.inf" on each line.
            val replaces = File(pack, "windows-drivers-replaces.txt").takeIf { it.isFile }?.let { String(checked(pack, it, sums)) }.orEmpty()
                .lines().map { it.trim() }.filter { it.isNotEmpty() && !it.startsWith("#") }.map { it.split('\t') }
                .onEach { if (it.size != 2 || !File(pack, it[0]).isDirectory) throw GradleException("$pack: $it is no driver and what it replaces") }
                .groupBy({ it[0] }, { it[1] })
            var taken = 0
            for (folder in pack.listFiles()!!.filter { it.isDirectory && it.name != "certificates" }.sortedBy { it.name }) {
                val id = folder.name
                if (id in skip) {
                    logger.lifecycle("windows drivers: without $id: ${skip[id]}")
                    continue
                }
                if (!Regex("[A-Za-z0-9_-][A-Za-z0-9._-]{0,63}").matches(id) || ".." in id)
                    throw GradleException("$folder: no name for a driver")
                if (drivers.any { it["id"] == id }) throw GradleException("$folder: there is another $id")
                val inf = folder.listFiles()!!.filter { it.extension.equals("inf", true) }.singleOrNull()
                    ?: throw GradleException("$folder needs to have one INF")
                val lines = infText(inf).lines().map { it.substringBefore(';').trim() }
                val version = lines.dropWhile { !it.equals("[Version]", true) }.drop(1).takeWhile { !it.startsWith("[") }
                    .filter { '=' in it }.associate { it.substringBefore('=').trim().lowercase() to it.substringAfter('=').trim() }
                if (lines.none { it.contains("NTarm64", true) }) throw GradleException("$inf is not for ARM64")
                val catalog = version.entries.firstOrNull { it.key.startsWith("catalogfile") }?.value
                    ?: throw GradleException("$inf names no catalog, so it is not signed")
                if (folder.list()!!.none { it.equals(catalog, true) }) throw GradleException("$folder has no $catalog")
                folder.walkTopDown().filter { it.isFile }.forEach {
                    files["$id/${it.relativeTo(folder).invariantSeparatorsPath}"] = checked(pack, it, sums)
                }
                // One that is only for a device below ROOT has no hardware to find it: the device is made with it.
                var models = false
                val ids = mutableListOf<String>()
                for (line in lines) {
                    if (line.startsWith("[")) models = line.contains(".NTarm64", true) && !line.contains("install", true)
                    else if (models && '=' in line) ids += line.substringAfter('=').split(',').drop(1).map { it.trim().trim('"') }.filter { it.isNotEmpty() }
                }
                val root = ids.firstOrNull()?.takeIf { ids.all { one -> one.startsWith("ROOT\\", true) } }
                drivers += mapOf("id" to id, "path" to id, "inf" to inf.name, "essential" to true,
                    "name" to "$id ${version["driverver"].orEmpty().substringAfter(',').trim()}".trim()) +
                    (if (root == null) emptyMap() else mapOf("rootDevice" to root)) +
                    (replaces[id]?.let { mapOf("replaces" to it) } ?: emptyMap()) +
                    if (oneVersion.get()) mapOf("set" to "winvdisks") else emptyMap()
                taken++
            }
            if (taken == 0) throw GradleException("$pack has no drivers in it")
            val found = File(pack, "certificates").listFiles().orEmpty().filter { it.extension.equals("cer", true) }.sorted()
            for (file in found) {
                val bytes = checked(pack, file, sums)
                val certificate = CertificateFactory.getInstance("X.509")
                    .generateCertificate(bytes.inputStream()) as X509Certificate
                val path = "certificates/${file.name}"
                if (files.put(path, bytes)?.contentEquals(bytes) == false) throw GradleException("$file: there is another one")
                val stores = mutableListOf<String>()
                if (certificate.subjectX500Principal == certificate.issuerX500Principal) stores += "ROOT"
                if (certificate.basicConstraints < 0) stores += "TrustedPublisher"
                if (certificates.none { it["path"] == path }) certificates += mapOf("path" to path, "stores" to stores)
            }
            if (found.isEmpty()) logger.warn("windows drivers: $pack has no certificates")
            logger.lifecycle("windows drivers: $taken from $pack")
        }
        val output = File(outputDirectory.get().asFile, assetFolder.get())
        output.deleteRecursively()
        output.mkdirs()
        File(output, "manifest.json").writeText(
            JsonOutput.prettyPrint(JsonOutput.toJson(mapOf("drivers" to drivers, "certs" to certificates))))
        // Like next to like, and 128 MiB to find it in: as small as with 7z, and the tablet has the memory for it.
        // The filter is for the code of ARM64, which most of it is. It takes xz 5.4 or later.
        val order = files.entries.sortedWith(compareBy(
            { machine(it.value) }, { it.key.substringAfterLast('.').lowercase() }, { it.key.substringAfterLast('/').lowercase() }))
        val xz = ProcessBuilder("xz", "-z", "-c", "-T1", "--arm64", "--lzma2=preset=9e,dict=128MiB")
            .redirectOutput(File(output, "files.tar.xz")).redirectError(ProcessBuilder.Redirect.INHERIT).start()
        xz.outputStream.buffered(1 shl 20).use { tar ->
            for ((name, bytes) in order) {
                tar.write(tarHeader(name, bytes.size))
                tar.write(bytes)
                tar.write(ByteArray((512 - bytes.size % 512) % 512))
            }
            tar.write(ByteArray(1024))
        }
        if (xz.waitFor() != 0) throw GradleException("xz could not pack the drivers")
        logger.warn("windows drivers: this APK has the files of others in it. Pass it on only if you may pass them on.")
    }
}

/** Folders, with the separator of PATH between them. Without any, the app has the drivers of prebuilt/ alone. */
fun driverPacks(property: String, variable: String): List<File> = providers.gradleProperty(property)
    .orElse(providers.environmentVariable(variable)).orNull.orEmpty()
    .split(File.pathSeparator).filter { it.isNotBlank() }.map { rootProject.file(it.trim()) }

fun packDrivers(name: String, folder: String, packs: List<File>, without: Set<String>) = tasks.register<PackWindowsDriversTask>(name) {
    packFiles.from(packs.map { fileTree(it) })
    packDirectories.set(packs)
    skipList.set(rootProject.layout.projectDirectory.file("windows-drivers-skip.txt"))
    elsewhere.set(without)
    assetFolder.set(folder)
    oneVersion.set(folder == "windows-drivers-disk")
    outputDirectory.set(layout.buildDirectory.dir("generated/$folder"))
}

val windowsDriverPacks = driverPacks("auxos.windowsDrivers", "AUXOS_WINDOWS_DRIVERS")
/** Those that a virtual disk starts with. By themselves, as others make them: a new one does not have all the rest compressed again. */
val windowsDiskDriverPacks = driverPacks("auxos.windowsDiskDrivers", "AUXOS_WINDOWS_DISK_DRIVERS")
val packWindowsDrivers = packDrivers("packWindowsDrivers", "windows-drivers-extra", windowsDriverPacks,
    windowsDiskDriverPacks.flatMap { it.listFiles().orEmpty().filter { one -> one.isDirectory && one.name != "certificates" } }.map { it.name }.toSet())
val packWindowsDiskDrivers = packDrivers("packWindowsDiskDrivers", "windows-drivers-disk", windowsDiskDriverPacks, emptySet())
/** A folder with what these two tasks made, windows-drivers-extra/ and windows-drivers-disk/, which goes into the app as it is. */
val packedDrivers = providers.gradleProperty("auxos.packedDrivers")
    .orElse(providers.environmentVariable("AUXOS_PACKED_DRIVERS")).orNull?.takeIf { it.isNotBlank() }?.let { rootProject.file(it.trim()) }

val prebuiltAssetDirectory = rootProject.layout.projectDirectory.dir("prebuilt/assets")
val generateAssetManifest = tasks.register<GenerateAssetManifestTask>("generateAssetManifest") {
    assetFiles.from(fileTree(prebuiltAssetDirectory))
    assetDirectory.set(prebuiltAssetDirectory)
    outputDirectory.set(layout.buildDirectory.dir("generated/asset-manifest"))
}

androidComponents {
    onVariants(selector().all()) { variant ->
        variant.sources.assets?.addGeneratedSourceDirectory(
            generateAssetManifest,
            GenerateAssetManifestTask::outputDirectory,
        )
        if (packedDrivers != null) variant.sources.assets?.addStaticSourceDirectory(packedDrivers.path)
        if (windowsDriverPacks.isNotEmpty()) variant.sources.assets?.addGeneratedSourceDirectory(
            packWindowsDrivers,
            PackWindowsDriversTask::outputDirectory,
        )
        if (windowsDiskDriverPacks.isNotEmpty()) variant.sources.assets?.addGeneratedSourceDirectory(
            packWindowsDiskDrivers,
            PackWindowsDriversTask::outputDirectory,
        )
    }
}

/** What `git log` says of the commit being built; null without git or a checkout. */
fun ofCommit(format: String): String? = try {
    val git = providers.exec {
        workingDir = rootDir
        commandLine("git", "log", "-1", "--date=format:%Y.%m.%d", "--abbrev=12", "--format=$format")
        isIgnoreExitValue = true
    }
    git.standardOutput.asText.get().trim().takeIf { git.result.get().exitValue == 0 && it.isNotEmpty() }
} catch (e: Exception) {
    null
}

/** git first, then the Gradle property or environment variable `name`, for a build outside a checkout. */
fun ofBuild(format: String, name: String): String? = ofCommit(format)
    ?: providers.gradleProperty(name).orNull
    ?: providers.environmentVariable(name).orNull

// YYYY.MM.DD.r<12-char SHA>, by the commit's date, so a rebuild of one commit keeps its version.
val aklVersion: String = ofBuild("%cd.r%h", "AKL_VERSION") ?: "0.1.0-dev"

// The minutes since 1970 at the commit: a later commit is a newer version, for Android and for the update check.
val aklVersionCode: Int = ofBuild("%ct", "AKL_VERSION_TIME")?.toLongOrNull()?.let { (it / 60).toInt() } ?: 1

/** Of prebuilt/jniLibs/arm64-v8a/libwintool.so, which packaging must then leave as it is. */
fun wintoolHash(): String = providers.fileContents(
    layout.projectDirectory.file("../prebuilt/jniLibs/arm64-v8a/libwintool.so")
).asBytes.orNull?.let { bytes ->
    MessageDigest.getInstance("SHA-256").digest(bytes).joinToString("") { "%02x".format(it) }
}.orEmpty().also { logger.lifecycle("wintool: ${it.ifEmpty { "none" }}") }

android {
    namespace = "cn.classfun.auxos.launcher"
    compileSdk {
        version = release(37) {
        }
    }
    ndkVersion = "29.0.14206865"

    defaultConfig {
        applicationId = "cn.classfun.auxos.launcher"
        // GKI kernels, which the kexec module targets, start with Android 12.
        minSdk = 31
        targetSdk = 37
        versionCode = aklVersionCode
        versionName = aklVersion

        ndk {
            abiFilters += listOf("arm64-v8a")
        }
        // The root service runs only this wintool. Empty in a build without one.
        buildConfigField("String", "WINTOOL_SHA256", "\"${wintoolHash()}\"")
        externalNativeBuild {
            cmake {
                arguments += "-DAKL_VERSION=${versionName}"
                arguments += "-DAKL_JNI=ON"
                arguments += "-DAKL_CLI=ON"
            }
        }
    }

    externalNativeBuild {
        cmake {
            // libauxkexec-load.so, libauxkexec-load.jni.so and the auxkexec-load CLI
            path = file("../native/CMakeLists.txt")
            version = "3.22.1"
        }
    }

    buildTypes {
        release {
            isMinifyEnabled = false
            proguardFiles(
                getDefaultProguardFile("proguard-android-optimize.txt"),
                "proguard-rules.pro"
            )
        }
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    buildFeatures {
        aidl = true
        buildConfig = true
    }
    sourceSets {
        getByName("main") {
            // The built-in AuxOS (zstd-compressed) and the kexec modules per GKI
            // generation are build inputs kept out of git: see prebuilt/README.md.
            assets.srcDir(rootProject.file("prebuilt/assets"))
            // wintool, as lib/arm64-v8a/libwintool.so: only there may a program lie that the app runs
            jniLibs.srcDir(rootProject.file("prebuilt/jniLibs"))
        }
    }
    packaging {
        jniLibs {
            // Extracted to nativeLibraryDir, so the root service process loads
            // libauxkexec-load.jni.so from a real path.
            useLegacyPackaging = true
            // else it is stripped, and is no longer the file of WINTOOL_SHA256
            keepDebugSymbols += "**/libwintool.so"
            // the file system tools: static programs, stripped already
            keepDebugSymbols += listOf("mke2fs", "e2fsck", "resize2fs", "mkfs.f2fs", "fsck.f2fs", "mkfs.exfat").map { "**/lib$it.so" }
        }
    }
    androidResources {
        // already compressed: storing them deflated again gains nothing
        noCompress += listOf("zst", "ko", "xz")
    }
}

dependencies {
    implementation(libs.activity)
    implementation(libs.core)
    implementation(libs.lifecycle.livedata)
    implementation(libs.lifecycle.viewmodel)
    implementation(libs.appcompat)
    implementation(libs.material)
    implementation(libs.libsu.core)
    implementation(libs.libsu.service)
    implementation(libs.zstd) { artifact { type = "aar" } }
    implementation(libs.xz)
    implementation(libs.markwon.core)
    implementation(libs.markwon.tables)
    implementation(libs.markwon.strikethrough)
    testImplementation(libs.junit)
    testImplementation(libs.json.jvm)
}
