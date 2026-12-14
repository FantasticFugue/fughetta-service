package fughetta.kotlin

import java.nio.file.Path
import java.nio.file.Files
import kotlinx.serialization.json.*
import com.intellij.psi.util.PsiTreeUtil
import org.jetbrains.kotlin.analysis.api.analyze
import org.jetbrains.kotlin.analysis.api.components.KaDiagnosticCheckerFilter
import org.jetbrains.kotlin.analysis.api.renderer.declarations.impl.KaDeclarationRendererForSource
import org.jetbrains.kotlin.analysis.api.symbols.*
import org.jetbrains.kotlin.idea.references.mainReference
import org.jetbrains.kotlin.psi.*

fun main() {
    Workspace(Path.of("/project"), "main").use { compiler ->
        fughetta.jvm.serve { manifest -> analyzeModule(manifest, compiler) }
    }
}

private class Positions(val path: String, text: String) {
    val bytes = IntArray(text.length + 1)
    private val starts = mutableListOf(0)

    init {
        var index = 0
        while (index < text.length) {
            val point = text.codePointAt(index)
            val next = index + Character.charCount(point)
            bytes[next] = bytes[index] + when {
                point < 128 -> 1
                point < 2048 -> 2
                point < 65536 -> 3
                else -> 4
            }
            if (point == 10) starts.add(next)
            index = next
        }
    }

    fun location(out: JsonObjectBuilder, offset: Int) = with(out) {
        val line = starts.binarySearch(offset).let { if (it < 0) -it - 2 else it }
        put("path", path)
        put("line", line + 1)
        put("column", bytes[offset] - bytes[starts[line]] + 1)
    }
}

internal fun analyzeModule(manifest: Path, workspace: Workspace): JsonObject {
    val root = Path.of("/project")
    val objects = Json.parseToJsonElement(Files.readString(manifest)).jsonObject.mapValues { it.value.jsonPrimitive.content }
    val jdk = Path.of(System.getProperty("java.home"))
    val stdlib = Path.of(Unit::class.java.protectionDomain.codeSource.location.toURI())
    val modules = listOf(ModuleInputs("main", objects.keys.map(root::resolve), listOf(stdlib), jdk, emptyList(), emptyList()))
    val documents = modules.flatMap { it.sources }.distinct().associateWith { file ->
        val name = root.relativize(file).toString()
        val source = manifest.resolveSibling(objects.getValue(name))
        Files.readString(source)
    }
    val diagnostics = mutableListOf<JsonObject>()
    val symbols = mutableListOf<JsonObject>()
    workspace.install(modules, documents)
    workspace.withEnvironment { environment ->
        val files = environment.session.modulesWithFiles.values.flatten().filterIsInstance<KtFile>()
        val positions = files.associateWith { Positions(root.relativize(Path.of(it.virtualFile.path)).toString(), it.text) }
        val identities = Identities("main")
        val units = modules.flatMap { module -> module.sources.map { it to module.id } }.toMap()
        val anchors = mutableMapOf<KtNamedDeclaration, JsonObject>()
        for (file in files) {
            val counts = mutableMapOf<String, Int>()
            for (element in PsiTreeUtil.collectElementsOfType(file, KtNamedDeclaration::class.java)) {
                val scope = generateSequence<com.intellij.psi.PsiElement>(element) { it.parent }
                    .filterIsInstance<KtNamedDeclaration>().joinToString("/") { "${it.javaClass.simpleName}:${it.name}" }
                val ordinal = counts.getOrDefault(scope, 0)
                counts[scope] = ordinal + 1
                anchors[element] = buildJsonObject {
                    put("file", positions.getValue(file).path)
                    put("scope", scope)
                    put("ordinal", ordinal)
                }
            }
        }
        for (file in files) analyze(file) {
            val at = positions.getValue(file)
            fun diagnostic(range: com.intellij.openapi.util.TextRange, severity: String, message: String) {
                diagnostics.add(buildJsonObject {
                    at.location(this, range.startOffset)
                    put("offset", at.bytes[range.startOffset])
                    put("end", at.bytes[range.endOffset])
                    put("severity", severity)
                    put("message", message)
                })
            }
            PsiTreeUtil.collectElementsOfType(file, com.intellij.psi.PsiErrorElement::class.java).forEach {
                diagnostic(it.textRange, "error", it.errorDescription)
            }
            file.diagnostics(KaDiagnosticCheckerFilter.EXTENDED_AND_COMMON_CHECKERS).forEach {
                diagnostic(it.textRanges.firstOrNull() ?: it.psi.textRange, it.severity.name.lowercase(), it.defaultMessage)
            }
            fun record(symbol: KaDeclarationSymbol, offset: Int, role: String) {
                val declaration = symbol.psi as? KtNamedDeclaration ?: return
                if (declaration.containingKtFile !in positions) return
                val id = identities.identify(this, symbol, { target ->
                    units.getValue(Path.of(requireNotNull(target.psi).containingFile.virtualFile.path))
                }, { target -> anchors.getValue(target.psi as KtNamedDeclaration) })
                val name = declaration.name ?: return
                val signature = symbol.render(KaDeclarationRendererForSource.WITH_QUALIFIED_NAMES)
                symbols.add(buildJsonObject {
                    at.location(this, offset)
                    put("offset", at.bytes[offset])
                    put("identity", id)
                    put("name", name)
                    put("type", signature)
                    put("role", role)
                })
            }
            PsiTreeUtil.collectElementsOfType(file, KtNamedDeclaration::class.java).forEach {
                if (it.nameIdentifier != null) record(it.symbol, it.textOffset, "definition")
            }
            PsiTreeUtil.collectElementsOfType(file, KtNameReferenceExpression::class.java).forEach {
                val target = it.mainReference.resolveToSymbols().singleOrNull() as? KaDeclarationSymbol
                if (target != null) record(target, it.textOffset, "reference")
            }
        }
    }
    return buildJsonObject {
        put("references", JsonArray(emptyList()))
        put("diagnostics", JsonArray(diagnostics))
        put("symbols", JsonArray(symbols))
    }
}
