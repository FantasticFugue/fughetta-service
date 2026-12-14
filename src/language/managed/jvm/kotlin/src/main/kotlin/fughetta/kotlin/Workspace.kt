package fughetta.kotlin

import java.nio.file.Path
import kotlinx.serialization.json.*
import org.jetbrains.kotlin.analysis.api.analyze
import org.jetbrains.kotlin.analysis.api.projectStructure.KaModule
import org.jetbrains.kotlin.analysis.api.symbols.KaSymbol
import org.jetbrains.kotlin.psi.KtFile

class Workspace(private val root: Path, private val project: String) : AutoCloseable {
    private var inputs: List<ModuleInputs> = emptyList()
    private var environment: Environment? = null
    fun install(next: List<ModuleInputs>, documents: Map<Path, String>) {
        val current = environment
        if (current != null && next == inputs && !current.javaNamesChanged(documents)) {
            current.update(documents)
            return
        }
        val nextSources = next.flatMap { it.sources }.map { it.toAbsolutePath().normalize() }.toSet()
        val oldGenerated = inputs.flatMap { it.generated.entries }.associate { it.key.toAbsolutePath().normalize() to it.value }
        val nextGenerated = next.flatMap { it.generated.entries }.associate { it.key.toAbsolutePath().normalize() to it.value }
        val texts = current?.sourceTexts().orEmpty().filterKeys { it in nextSources && oldGenerated[it] == nextGenerated[it] } +
            documents.mapKeys { it.key.toAbsolutePath().normalize() }
        val replacement = Environment(next, refreshArchives = current != null &&
            next.associate { it.id to it.binaryInputs } != inputs.associate { it.id to it.binaryInputs }, documents = texts)
        try {
            replacement.update(documents)
        } catch (error: Throwable) {
            replacement.close()
            throw error
        }
        environment = replacement
        inputs = next.toList()
        current?.close()
    }

    internal fun withEnvironment(block: (Environment) -> Unit) = block(checkNotNull(environment))

    fun moduleInputs(module: String): ModuleInputs = inputs.single { it.id == module }

    fun dependencies(module: String): List<String> {
        val selected = linkedSetOf<String>()
        fun visit(id: String) {
            val input = moduleInputs(id)
            (input.dependencies + input.friends).forEach { if (selected.add(it)) visit(it) }
        }
        visit(module)
        return selected.toList()
    }

    fun opaqueInputs(module: String) = (listOf(module) + dependencies(module)).any { it in checkNotNull(environment).opaqueModules }

    @OptIn(org.jetbrains.kotlin.analysis.api.KaPlatformInterface::class)
    fun observe(module: String, selectors: List<String>? = null): SemanticValues? {
        if (inputs.none { it.id == module } || opaqueInputs(module)) return null
        return semanticValues(checkNotNull(environment), module, selectors)
    }

    fun units(files: Set<Path> = emptySet()): List<String> = inputs.filter { input ->
        files.isEmpty() || input.sources.any { it in files }
    }.map { it.id }

    fun evaluate(module: String, unit: String, context: String,
                 externalModule: (KaModule) -> String, anchor: (KaSymbol) -> JsonObject): Projection {
        val installed = checkNotNull(environment) { "Kotlin workspace has not been installed" }
        val selected = requireNotNull(installed.modules[module]) { "unknown Kotlin module: $module" }
        val moduleIds = installed.modules.entries.associate { it.value to it.key }
        val result = Projection(root, project, unit, context, inputs.single { it.id == module }.generated.keys,
            dependencies(module).toSet())
        for (file in installed.session.modulesWithFiles.getValue(selected).filterIsInstance<KtFile>()) {
            analyze(file) {
                result.file(this, file, module = { symbol ->
                    val owner = symbol.containingModule
                    moduleIds[owner] ?: externalModule(owner)
                }, anchor = anchor)
            }
        }
        return result
    }

    override fun close() {
        environment?.close()
        environment = null
        inputs = emptyList()
    }
}
