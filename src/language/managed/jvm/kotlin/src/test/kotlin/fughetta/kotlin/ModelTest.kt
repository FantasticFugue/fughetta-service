package fughetta.kotlin

import java.io.ByteArrayOutputStream
import java.nio.file.Files
import java.nio.file.Path
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream
import kotlinx.serialization.json.*
import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertFailsWith
import kotlin.test.assertFalse
import kotlin.test.assertTrue

internal typealias MetadataRows = List<String>
internal fun MetadataRows.metadataSize(): Int = size
internal class FriendLibrary { fun value(): Int = 42 }
internal class AarCaller { fun callAar(value: String): Int = listOf(value).metadataSize() }

class ModelTest {
    @Test
    fun readsKotlinDeclarationsFromAndroidArchive() {
        fun zip(vararg entries: Pair<String, ByteArray>): ByteArray = ByteArrayOutputStream().also { bytes ->
            ZipOutputStream(bytes).use { archive ->
                for ((name, data) in entries) {
                    archive.putNextEntry(ZipEntry(name))
                    archive.write(data)
                }
            }
        }.toByteArray()
        fun classBytes(name: String) = checkNotNull(javaClass.getResourceAsStream("$name.class")).use { it.readBytes() }

        val path = Files.createTempFile("metadata-", ".aar")
        try {
            val primaryClass = classBytes("AarCaller")
            val primary = zip("fughetta/kotlin/AarCaller.class" to primaryClass,
                "classes.jar" to zip("fughetta/kotlin/FriendLibrary.class" to classBytes("FriendLibrary")))
            val declarationsJar = zip("fughetta/kotlin/ModelTestKt.class" to classBytes("ModelTestKt"))
            Files.write(path, zip("AndroidManifest.xml" to "<manifest package=\"fughetta.kotlin\"/>".toByteArray(),
                "libs/helper.jar" to declarationsJar, "classes.jar" to primary))
            val classes = Metadata.read(path, 0).getValue("classes").jsonArray.map { it.jsonObject }
                .associateBy { it.getValue("owner").jsonPrimitive.content }
            assertEquals(listOf("fughetta/kotlin/AarCaller", "fughetta/kotlin/ModelTestKt"), classes.keys.toList())
            val facade = classes.getValue("fughetta/kotlin/ModelTestKt")
            val declarations = facade.getValue("declarations").jsonArray.map { it.jsonObject }
                .associateBy { it.getValue("name").jsonPrimitive.content }
            assertEquals("type", declarations.getValue("MetadataRows").getValue("kind").jsonPrimitive.content)
            val signature = declarations.getValue("metadataSize").getValue("type")
            assertTrue(facade.getValue("types").jsonArray.map { it.jsonObject }.single { it["id"] == signature }.containsKey("receiver"))
            Files.write(path, zip("classes.jar" to primary, "libs/duplicate.jar" to zip("alias.class" to primaryClass)))
            val duplicate = assertFailsWith<IllegalArgumentException> { Metadata.read(path, 0) }
            assertEquals("duplicate JVM class in artifact: fughetta/kotlin/AarCaller", duplicate.message)
        } finally { Files.deleteIfExists(path) }
    }
}
