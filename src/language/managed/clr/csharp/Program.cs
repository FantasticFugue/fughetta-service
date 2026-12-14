using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.CSharp;
using Microsoft.CodeAnalysis.CSharp.Syntax;

namespace Fughetta.CSharp;

public sealed class Program
{
    public static int Main() => Compiler.Run(new Program().Compile);
    private CSharpCompilation? previous;
    private string[] configuration = [];
    private Dictionary<string, (SyntaxTree Tree, Document Doc)> byPath = new();
    private readonly Dictionary<string, MetadataReference> metadataCache = new();

    private MetadataReference LoadReference(string path)
    {
        if (!metadataCache.TryGetValue(path, out var reference))
        {
            reference = MetadataReference.CreateFromFile(path);
            metadataCache[path] = reference;
        }
        return reference;
    }

    private void Compile(Analysis analysis)
    {
        CSharpCompilation compilation;
        Dictionary<SyntaxTree, Document> documents = new();
        Dictionary<string, (SyntaxTree Tree, Document Doc)> nextByPath = new();
        var inputs = analysis.References;
        if (previous != null && configuration.SequenceEqual(inputs))
        {
            compilation = previous;
            var activePaths = new HashSet<string>(analysis.Documents.Select(doc => doc.Path));
            var removed = byPath.Where(entry => !activePaths.Contains(entry.Key)).Select(entry => entry.Value.Tree).ToList();
            if (removed.Count > 0)
                compilation = compilation.RemoveSyntaxTrees(removed);
            var added = new List<SyntaxTree>();
            foreach (var doc in analysis.Documents)
            {
                if (byPath.TryGetValue(doc.Path, out var existing))
                {
                    var tree = existing.Tree;
                    if (!ReferenceEquals(existing.Doc, doc))
                    {
                        var updated = tree.WithChangedText(Microsoft.CodeAnalysis.Text.SourceText.From(doc.Source));
                        compilation = compilation.ReplaceSyntaxTree(tree, updated);
                        tree = updated;
                    }
                    documents.Add(tree, doc);
                    nextByPath.Add(doc.Path, (tree, doc));
                }
                else
                {
                    var tree = CSharpSyntaxTree.ParseText(doc.Source, path: doc.Path);
                    added.Add(tree);
                    documents.Add(tree, doc);
                    nextByPath.Add(doc.Path, (tree, doc));
                }
            }
            if (added.Count > 0)
                compilation = compilation.AddSyntaxTrees(added);
        }
        else
        {
            foreach (var doc in analysis.Documents)
            {
                var tree = CSharpSyntaxTree.ParseText(doc.Source, path: doc.Path);
                documents.Add(tree, doc);
                nextByPath.Add(doc.Path, (tree, doc));
            }
            compilation = CSharpCompilation.Create(analysis.Assembly, documents.Keys,
                inputs.Select(LoadReference),
                new CSharpCompilationOptions(OutputKind.DynamicallyLinkedLibrary));
        }
        configuration = inputs;
        previous = compilation;
        byPath = nextByPath;
        var diagnostics = compilation.GetDiagnostics();
        foreach (var diagnostic in diagnostics)
        {
            if (diagnostic.Severity is not (DiagnosticSeverity.Error or DiagnosticSeverity.Warning)) continue;
            var location = diagnostic.Location;
            var doc = location.SourceTree is { } source ? documents[source] : analysis.Documents[0];
            analysis.Diagnostic(doc, location.SourceSpan.Start, location.SourceSpan.End,
                diagnostic.Severity == DiagnosticSeverity.Error ? "error" : "warning", diagnostic.GetMessage());
        }
        var identifiers = new Dictionary<ISymbol, string>(SymbolEqualityComparer.Default);
        var ordinals = new Dictionary<string, int>();
        string Identity(ISymbol symbol, Document origin)
        {
            if (identifiers.TryGetValue(symbol, out var id)) return id;
            if (symbol.GetDocumentationCommentId() is { } key)
                return identifiers[symbol] = $"csharp:{analysis.Assembly}:{key}";
            var owner = symbol.ContainingSymbol is { } parent ? Identity(parent, origin) : $"csharp:{analysis.Assembly}";
            var scope = $"{owner}/{origin.Path}/{symbol.Kind}:{symbol.MetadataName}";
            var ordinal = ordinals.GetValueOrDefault(scope);
            ordinals[scope] = ordinal + 1;
            return identifiers[symbol] = $"{scope}:{ordinal}";
        }
        foreach (var (tree, doc) in documents)
        {
            var model = compilation.GetSemanticModel(tree);
            foreach (var node in tree.GetRoot().DescendantNodes())
            {
                var reference = node as SimpleNameSyntax;
                if (reference == null && node is not (MemberDeclarationSyntax or VariableDeclaratorSyntax or ParameterSyntax or
                    TypeParameterSyntax or LocalFunctionStatementSyntax or SingleVariableDesignationSyntax or ForEachStatementSyntax or
                    CatchDeclarationSyntax or QueryClauseSyntax or LabeledStatementSyntax)) continue;
                var symbol = reference == null ? model.GetDeclaredSymbol(node) : model.GetSymbolInfo(reference).Symbol;
                if (symbol == null || symbol.IsImplicitlyDeclared || symbol.Kind == SymbolKind.ErrorType) continue;
                var original = (symbol is IMethodSymbol method ? method.ReducedFrom ?? method : symbol).OriginalDefinition;
                if (original.Locations.FirstOrDefault() is not { SourceTree: { } file } declaration) continue;
                var origin = documents[file];
                var offset = declaration.SourceSpan.Start;
                if (reference == null && file != tree) continue;
                analysis.Symbol(doc, reference?.Identifier.SpanStart ?? offset, Identity(original, origin),
                    original.Name, symbol.ToDisplayString(SymbolDisplayFormat.CSharpErrorMessageFormat), reference == null);
            }
        }
    }

}
