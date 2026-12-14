package fughetta.scala

import java.nio.file.Files
import java.nio.file.Path
import kotlinx.serialization.json.*

fun main() {
    val base = Path.of("/project")
    fughetta.jvm.serve { manifest -> compile(base, manifest) }
}

private fun compile(base: Path, manifest: Path): JsonObject {
    val objects = Json.parseToJsonElement(Files.readString(manifest)).jsonObject.mapValues { it.value.jsonPrimitive.content }
    val jdk = Path.of(System.getProperty("java.home"))
    val library = Path.of(scala.Option::class.java.protectionDomain.codeSource.location.toURI())
    val modules = listOf(ModuleInputs("main", objects.keys.map(base::resolve), listOf(Library(library, "scala-library")), jdk, emptyList()))
    val files = modules.flatMap { it.sources }.distinct().map { file ->
        val name = base.relativize(file).wire()
        val source = manifest.resolveSibling(objects.getValue(name))
        Source(file, Files.readString(source), false, name)
    }
    val batch = CompilationBatch(base, "main", modules, files.associate { it.file to it.text }, objects.keys)
    val results = modules.filter { it.sources.isNotEmpty() }.map { batch.evaluate(it.id).analysis(files) }
    return buildJsonObject {
        for (key in listOf("references", "symbols", "diagnostics"))
            put(key, JsonArray(results.flatMap { it.rows(key) }.distinct()))
    }
}
