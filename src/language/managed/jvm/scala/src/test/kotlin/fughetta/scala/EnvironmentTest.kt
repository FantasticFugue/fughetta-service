package fughetta.scala

import java.nio.file.Files
import java.nio.file.Path
import java.util.jar.JarEntry
import java.util.jar.JarOutputStream
import kotlin.io.path.ExperimentalPathApi
import kotlin.io.path.deleteRecursively
import kotlin.test.*
import kotlinx.serialization.json.*
import scala.reflect.io.AbstractFile

internal val javaHome = Path.of(System.getProperty("java.home"))
internal val scalaLibrary = Path.of(System.getProperty("fughetta.scala.library"))

@OptIn(ExperimentalPathApi::class)
internal fun inWorkspace(test: (Path) -> Unit) {
    val root = Files.createTempDirectory("scala-workspace-")
    try { test(root) } finally { root.deleteRecursively() }
}

class EnvironmentTest {
    @Test
    fun compilesVirtualScalaAndJavaExportsAndReadsScalaMetadata() = inWorkspace { root ->
        val library = Files.copy(scalaLibrary, root.resolve("sdk-object"))
        val inputs = ModuleInputs("core", listOf(root.resolve("Core.scala"), root.resolve("JavaApi.java")),
            listOf(Library(library, "object:stdlib")), javaHome, emptyList())
        val sources = listOf(
            Source(inputs.sources[0], """package demo
                |trait Service { def answer(i: Int): Int }
                |object Core extends Service { override def answer(i: Int): Int = JavaApi.increment(i) }
                |""".trimMargin(), false),
            Source(inputs.sources[1], """package demo;
                |public class JavaApi { public static int increment(int i) { return Core$.MODULE$.answer(i) + 1; } }
                |""".trimMargin(), false),
        )
        var typed = 0
        val output = Environment(inputs, emptyList()).compile(sources, export = true, typed = { compilation ->
            assertNotNull(semanticValues(compilation))
            typed++
        }).use {
            assertTrue(it.messages.isEmpty(), it.messages.toString())
            assertNotNull(it.exports)
        }
        assertEquals(1, typed)
        val app = inputs.copy(id = "app", sources = listOf(root.resolve("program.sc")), dependencies = listOf("core"))
        Environment(app, listOf(output)).compile(listOf(
            Source(app.sources.single(), "#!/usr/bin/env scala\nval value = demo.JavaApi.increment(demo.Core.answer(1))\n", false),
        )).use { assertTrue(it.messages.isEmpty(), it.messages.toString()) }

        run {
            val script = app.sources.single()
            val mill = root.resolve("build.sc")
            val cli = root.resolve("cli.sc")
            val edits = sources.associate { it.file to it.text } + mapOf(
                script to "val value = demo.JavaApi.increment(demo.Core.answer(1))\n",
                mill to "import mill._\n",
                cli to "//> using dep example:library:1\n",
            )
            val batch = CompilationBatch(root, "project", listOf(inputs.copy(directory = root)), edits, emptySet())
            val scriptUnit = "script:program.sc"
            assertEquals(listOf(scriptUnit), batch.units(setOf(script, mill, cli)))
            val report = batch.evaluate(scriptUnit).analysis(edits.map { (path, text) -> Source(path, text, false) })
            assertTrue(report.getValue("diagnostics").jsonArray.isEmpty(), report.toString())
        }

        fun writeJar(path: Path, includes: (String) -> Boolean) {
            JarOutputStream(Files.newOutputStream(path)).use { jar ->
                fun add(directory: AbstractFile, prefix: String = "") {
                    directory.items().forEach {
                        val name = prefix + it.name()
                        if (it.isDirectory()) add(it, "$name/")
                        else if (includes(name)) {
                            jar.putNextEntry(JarEntry(name)); jar.write(it.toByteArray()); jar.closeEntry()
                        }
                    }
                }
                add(output)
            }
        }
        val archive = root.resolve("core.jar")
        writeJar(archive) { true }
        val report = Metadata.read(listOf(archive), Runtime.version().feature())
        val classes = report.rows("classes").map { it.jsonObject }
        assertTrue(classes.all { it.text("language") == "scala" && it.text("domain") == "scala" })
        assertTrue(classes.none { it.text("owner") == "demo/JavaApi" })
        val core = classes.single { it.text("owner") == "demo/Core$" }
        val method = core.rows("declarations").map { it.jsonObject }.single { it.text("name") == "answer" }
        assertEquals("(I)I", method.rows("jvm_members").single().jsonObject.text("descriptor"))
    }
}
