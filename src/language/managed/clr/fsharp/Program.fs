namespace Fughetta

open System
open System.IO
open System.Text.Json.Nodes
open FSharp.Compiler.CodeAnalysis
open FSharp.Compiler.Diagnostics
open FSharp.Compiler.Symbols
open FSharp.Compiler.Text

module private ModuleAnalysis =
    let mutable currentSources = Map.empty<string, Document>
    let mutable currentTimestamps = Map.empty<string, DateTime>
    let mutable cachedReferences : string[] = [||]
    let mutable cachedOptions : FSharpProjectOptions option = None
    let checker =
        let source path = async {
            return currentSources.TryFind path |> Option.map (fun doc -> SourceText.ofString doc.Source)
        }
        FSharpChecker.Create(documentSource = DocumentSource.Custom source, keepAllBackgroundResolutions = true)

    let run (analysis: Analysis) =
        let documents = analysis.Documents |> Array.map (fun doc -> Path.GetFullPath(doc.Path), doc)
        let now = DateTime.UtcNow
        let nextTimestamps =
            documents
            |> Array.map (fun (path, doc) ->
                match currentSources.TryFind path, currentTimestamps.TryFind path with
                | Some prev, Some stamp when obj.ReferenceEquals(prev, doc) -> path, stamp
                | _ -> path, now)
            |> Map.ofArray
        let sources = Map.ofArray documents
        currentSources <- sources
        currentTimestamps <- nextTimestamps
        let baseOptions =
            match cachedOptions with
            | Some opts when cachedReferences.Length = analysis.References.Length && Array.forall2 (=) cachedReferences analysis.References -> opts
            | _ ->
                let arguments = [|
                    yield "--target:library"
                    yield "--targetprofile:netcore"
                    yield "--noframework"
                    yield "-r:" + typeof<list<int>>.Assembly.Location
                    for path in analysis.References do yield "-r:" + path
                |]
                let opts = checker.GetProjectOptionsFromCommandLineArgs(Path.GetFullPath("main.fsproj"), arguments)
                cachedReferences <- analysis.References
                cachedOptions <- Some opts
                opts
        let options =
            { baseOptions with
                SourceFiles = Array.map fst documents
                Stamp = Some now.Ticks }
        let result = checker.ParseAndCheckProject(options) |> Async.RunSynchronously
        for diagnostic in result.Diagnostics do
            if diagnostic.Severity = FSharpDiagnosticSeverity.Error || diagnostic.Severity = FSharpDiagnosticSeverity.Warning then
                let range = diagnostic.Range
                let doc = sources.TryFind range.FileName |> Option.defaultValue analysis.Documents[0]
                let severity = if diagnostic.Severity = FSharpDiagnosticSeverity.Error then "error" else "warning"
                analysis.Diagnostic(doc, doc.Position(range.StartLine, range.StartColumn), doc.Position(range.EndLine, range.EndColumn), severity, diagnostic.Message)
        let identities = Collections.Generic.Dictionary<string * int * int * string,string>()
        let ordinals = Collections.Generic.Dictionary<string,int>()
        let identity (symbol: FSharpSymbol) path (declaration: range) =
            let location = path, declaration.StartLine, declaration.StartColumn, symbol.DisplayName
            match identities.TryGetValue location with
            | true, value -> value
            | _ ->
                let key =
                    match symbol with
                    | :? FSharpMemberOrFunctionOrValue as value when value.IsModuleValueOrMember -> value.XmlDocSig
                    | :? FSharpEntity as entity -> entity.XmlDocSig
                    | :? FSharpField as field -> field.XmlDocSig
                    | :? FSharpUnionCase as union -> union.XmlDocSig
                    | _ -> symbol.FullName
                let scope = $"fsharp:{analysis.Assembly}:{path}:{symbol.GetType().Name}:{key}"
                let ordinal = snd (ordinals.TryGetValue scope)
                ordinals[scope] <- ordinal + 1
                let value = $"{scope}:{ordinal}"
                identities[location] <- value
                value
        for item in result.GetAllUsesOfAllSymbols() do
            let symbol = item.Symbol
            match sources.TryFind item.Range.FileName, symbol.DeclarationLocation with
            | Some doc, Some declaration when sources.ContainsKey declaration.FileName ->
                let origin = sources[declaration.FileName]
                let signature =
                    match symbol with
                    | :? FSharpMemberOrFunctionOrValue as value -> value.FullType.Format(item.DisplayContext)
                    | _ -> symbol.DisplayName
                let start = doc.Position(item.Range.StartLine, item.Range.StartColumn)
                let finish = doc.Position(item.Range.EndLine, item.Range.EndColumn)
                let name = finish - symbol.DisplayName.Length
                let position =
                    if name > start && doc.Source[name - 1] = '.' &&
                       String.CompareOrdinal(doc.Source, name, symbol.DisplayName, 0, symbol.DisplayName.Length) = 0 then name
                    else start
                analysis.Symbol(doc, position, identity symbol origin.Path declaration, symbol.DisplayName, signature, item.IsFromDefinition)
            | _ -> ()

module Program =
    [<EntryPoint>]
    let main _ = Compiler.Run(Action<Analysis>(ModuleAnalysis.run))
