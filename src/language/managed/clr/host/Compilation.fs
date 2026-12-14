namespace Fughetta

open System
open System.Text.Json.Nodes

open System.IO
open System.Text
open Json

type Document(path: string, source: string) =
    let lines = [| yield 0
                   for index in 0 .. source.Length - 1 do
                       if source[index] = '\n' then yield index + 1 |]
    let offsets = Array.zeroCreate<int> (source.Length + 1)
    do
        let mutable index = 0
        for rune in source.EnumerateRunes() do
            let next = index + rune.Utf16SequenceLength
            offsets[next] <- offsets[index] + rune.Utf8SequenceLength
            index <- next
    member _.Path = path
    member _.Source = source
    member _.Position(line, column) =
        if line > lines.Length then source.Length
        else min source.Length (lines[max 0 (line - 1)] + column)
    member _.Offset(index) = offsets[index]
    member _.Location(index) =
        let found = Array.BinarySearch(lines, index)
        let line = if found < 0 then ~~~found - 1 else found
        ["path", text path; "offset", number offsets[index]; "line", number (line + 1); "column", number (1 + offsets[index] - offsets[lines[line]])]

type Analysis(parameters: JsonNode, previous: Map<string, string * Document>) =
    let manifest = field parameters "manifest"
    let input = JsonNode.Parse(File.ReadAllText manifest)
    let order = parameters["sources"].AsArray()
    let names =
        if order.Count = 0 then input.AsObject() |> Seq.map (fun pair -> pair.Key) |> Seq.sort |> Seq.toArray
        else order |> Seq.map (fun path -> path.GetValue<string>()) |> Seq.toArray
    let cached =
        names |> Array.map (fun path ->
            let key = field input path
            let doc =
                match previous.TryFind path with
                | Some (known, doc) when known = key -> doc
                | _ ->
                    let source = File.ReadAllText(Path.Combine(Path.GetDirectoryName manifest, key))
                    Document(path, source)
            path, (key, doc)) |> Map.ofArray
    let documents = names |> Array.map (fun path -> snd cached[path])
    let references = Directory.GetFiles(Path.GetDirectoryName(typeof<obj>.Assembly.Location), "*.dll")
    let diagnostics = JsonArray()
    let symbols = JsonArray()
    member _.Cached = cached
    member _.Documents = documents
    member _.References = references
    member _.Assembly = "main"
    member _.Diagnostic(doc: Document, start, finish, severity, message) =
        diagnostics.Add(object (doc.Location(start) @ ["end", number (doc.Offset finish); "severity", text severity; "message", text message]))
    member _.Symbol(doc: Document, start, identity, name, signature, definition) =
        symbols.Add(object (doc.Location(start) @ ["identity", text identity; "name", text name; "type", text signature
                                                   "role", text (if definition then "definition" else "reference")]))
    member this.Result =
        let output = object ["diagnostics", diagnostics; "symbols", symbols]
        output["references"] <- strings this.References
        output

type Compiler =
    static member Run(compile: Action<Analysis>) =
        use output = new StreamWriter(Console.OpenStandardOutput(), UTF8Encoding(false), AutoFlush = true)
        Console.SetOut(Console.Error)
        let mutable documents = Map.empty
        let mutable line = Console.ReadLine()
        while not (isNull line) do
            let request = JsonNode.Parse(line)
            let response =
                try
                    let analysis = Analysis(request["params"], documents)
                    compile.Invoke analysis
                    documents <- analysis.Cached
                    object ["request_id", copy request["request_id"]; "result", analysis.Result]
                with error -> object ["request_id", copy request["request_id"]; "error", text error.Message]
            output.WriteLine(response.ToJsonString())
            line <- Console.ReadLine()
        0
