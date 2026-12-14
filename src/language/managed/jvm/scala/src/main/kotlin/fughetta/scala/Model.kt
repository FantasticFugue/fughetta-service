package fughetta.scala

import java.nio.file.Path
import kotlinx.serialization.json.*

internal fun JsonObject.text(key: String) = getValue(key).jsonPrimitive.content
internal fun JsonObject.rows(key: String) = getValue(key).jsonArray
internal fun Path.wire() = toString().replace('\\', '/')
internal fun Iterable<String>.strings() = JsonArray(map(::JsonPrimitive))

internal data class Library(val path: Path, val module: String)

internal data class ModuleInputs(
    val id: String,
    val sources: List<Path>,
    val libraries: List<Library>,
    val jdk: Path,
    val dependencies: List<String>,
    val compilerArguments: List<String> = emptyList(),
    val plugins: List<Path> = emptyList(),
    val generated: Map<Path, Path> = emptyMap(),
    val binaryInputs: Map<String, String> = emptyMap(),
    val directory: Path? = null,
    val projectedSources: Set<Path>? = null,
)
