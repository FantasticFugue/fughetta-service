package fughetta.scala

import java.nio.file.Files
import java.nio.file.Path
import scala.reflect.io.VirtualDirectory

internal class CompilationBatch(private val root: Path, private val project: String, inputs: List<ModuleInputs>,
                                edits: Map<Path, String>, sourcePaths: Set<String>) {
    private data class Installed(val input: ModuleInputs, val texts: Map<Path, String>)

    private data class Compiled(val projection: Projection, val exports: VirtualDirectory?)

    private val installed: Map<String, Installed>
    private val compiled = mutableMapOf<String, Compiled>()

    init {
        val byId = inputs.associateBy { it.id }.toMutableMap()
        require(byId.size == inputs.size) { "duplicate Scala module id" }
        val documents = edits.toMutableMap()
        val modeledFiles = inputs.flatMap { it.sources }.toSet()
        (sourcePaths.map { root.resolve(it).normalize() } + edits.keys).distinct()
            .filter { it.startsWith(root) && it !in modeledFiles && it.fileName.toString().endsWith(".sc") &&
                it.fileName.toString() != "build.sc" }
            .sorted().forEach { script ->
                val owner = inputs.filter { unit -> unit.directory?.let(script::startsWith) == true }
                    .maxWithOrNull(compareBy<ModuleInputs> { it.directory!!.nameCount }.thenByDescending { it.id })
                    ?: return@forEach
                val text = edits[script] ?: Files.readString(script)
                if (text.lineSequence().any { it.trimStart().startsWith("//>") }) return@forEach
                documents[script] = text
                val id = "script:" + root.relativize(script).wire()
                require(byId.putIfAbsent(id, owner.copy(id = id, sources = owner.sources + listOf(script),
                    projectedSources = setOf(script))) == null) { "Scala script unit conflicts with a project unit: $id" }
            }
        val ordered = linkedSetOf<String>()
        val visiting = mutableSetOf<String>()
        fun visit(id: String) {
            if (id in ordered) return
            require(visiting.add(id)) { "cyclic Scala module dependency: $id" }
            requireNotNull(byId[id]) { "missing Scala module: $id" }.dependencies.forEach(::visit)
            visiting.remove(id)
            ordered.add(id)
        }
        byId.keys.forEach(::visit)

        installed = ordered.associateWith { id ->
            val input = byId.getValue(id)
            Installed(input, input.sources.associateWith { documents.getValue(it) })
        }
    }

    fun units(files: Set<Path>) = installed.values.filter { unit ->
        files.isEmpty() || (unit.input.projectedSources ?: unit.input.sources).any { it in files }
    }.map { it.input.id }

    private fun input(id: String) = requireNotNull(installed[id]) { "unknown Scala module: $id" }.input

    private fun dependencies(id: String): List<String> = buildList {
        val seen = mutableSetOf<String>()
        fun visit(module: String) {
            if (!seen.add(module)) return
            add(module)
            input(module).dependencies.forEach(::visit)
        }
        input(id).dependencies.forEach(::visit)
    }

    private fun compilation(id: String): Compiled {
        compiled[id]?.let { return it }
        val item = installed.getValue(id)
        val upstream = dependencies(id).mapNotNull { dependency ->
            compilation(dependency).exports?.let { it to dependency }
        }
        val environment = Environment(item.input, upstream.map { it.first })
        val sources = item.texts.map { (file, text) ->
            Source(file, text, file in item.input.generated, root.relativize(file).wire())
        }
        val producerPaths = upstream.associate { (output, dependency) -> output.path() to dependency }
        val export = installed.values.any { id in it.input.dependencies } ||
            item.input.projectedSources == null && sources.any { it.file.toString().endsWith(".java") }
        var projection: Projection? = null
        fun capture(typed: Compilation) {
            projection = Projection(root, project, item.input, typed, producerPaths)
        }
        return environment.compile(sources, export, ::capture).use { result ->
            if (projection == null) capture(result)
            val records = checkNotNull(projection)
            records.diagnostics(result.messages)
            Compiled(records, result.exports)
                .also { compiled[id] = it }
        }
    }

    fun evaluate(id: String): Projection = compilation(id).projection
}
