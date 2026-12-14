import Lean.Elab.Frontend
import Lean.Elab.ParseImportsFast
import Lean.Compiler.LCNF.EmitC
import Lean.Compiler.LCNF.PrettyPrinter
import Lean.Compiler.LCNF.PhaseExt
import Lean.Linter.PersistentLintLog
import Lean.Elab.DeclarationRange
import Lean.Util.Sorry

open Lean

private abbrev CommandSnap := Language.Lean.CommandParsedSnapshot

private structure Cursor where
  command : CommandSnap
  position : String.Pos.Raw
  contract : Option ConstantVal

private structure Replay where
  previous : Option Language.Lean.InitialSnapshot := none
  cursor : Option Cursor := none
  count : Nat := 0

private def plainTheorem (stx : Syntax) : Bool :=
  stx.isOfKind ``Parser.Command.declaration &&
  stx[0].getArgs.all (·.getArgs.isEmpty) &&
  stx[1].isOfKind ``Parser.Command.«theorem» &&
  stx[1][3].isOfKind ``Parser.Command.declValSimple &&
  stx[1][3][3].getArgs.isEmpty && !stx.hasMissing &&
  (stx[1][2].find? (·.isOfKind ``Parser.Term.byTactic)).isNone

private def theoremOf (env : Environment) (name : Name) : Option TheoremVal := do
  let some (.thmInfo thm) := env.find? name | none
  guard (thm.all == [name] && !thm.value.hasSorry)
  return thm

private def commandAt? (previous : Language.Lean.InitialSnapshot) (old : Syntax) : Option CommandSnap := do
  let pos ← old.getPos?
  let header ← previous.processedResult.get
  let mut cmd := header.firstCmdSnap.get
  while (← cmd.stx.getPos?) < pos do
    cmd := (← cmd.nextCmdSnap?).get
  guard (cmd.stx.eqWithInfo old)
  return cmd

private def following? (cmd : CommandSnap) (stx : Syntax) (contract : Option ConstantVal) : Option Cursor := do
  let next := (← cmd.nextCmdSnap?).get
  guard (plainTheorem next.stx)
  return { command := next, position := (← stx.getSubstring?).stopPos, contract }

private def sameContract (env : Environment) (expected : ConstantVal) : Bool := Id.run do
  let some actual := theoremOf env expected.name | return false
  return actual.levelParams == expected.levelParams && actual.type.equal expected.type

private partial def collectMissing (env oldEnv : Environment) (e : Expr)
    (visited : NameSet) (acc : Array ConstantInfo) : Option (NameSet × Array ConstantInfo) := do
  let mut vis := visited
  let mut out := acc
  for c in e.getUsedConstants do
    if env.contains c || vis.contains c then continue
    let some info := oldEnv.find? c | none
    match info with
    | .thmInfo t =>
      guard (!t.value.hasSorry)
      vis := vis.insert c
      let (v1, o1) ← collectMissing env oldEnv t.type vis out
      let (v2, o2) ← collectMissing env oldEnv t.value v1 o1
      vis := v2; out := o2.push info
    | .defnInfo d =>
      guard (!d.value.hasSorry)
      vis := vis.insert c
      let (v1, o1) ← collectMissing env oldEnv d.type vis out
      let (v2, o2) ← collectMissing env oldEnv d.value v1 o1
      vis := v2; out := o2.push info
    | _ => none
  return (vis, out)

open Elab Command in
private def replayTheorem (cache : IO.Ref Replay) : CommandElab := fun stx => do
  let ctx ← read
  let some snap := ctx.snap? | throwUnsupportedSyntax
  let state ← cache.get
  unless (state.previous.isSome || state.cursor.isSome) && ctx.macroStack.isEmpty do throwUnsupportedSyntax
  cache.set { count := state.count }
  unless plainTheorem stx do throwUnsupportedSyntax
  let scope ← getScope
  unless scope.attrs.isEmpty && !scope.isMeta do throwUnsupportedSyntax
  let env ← getEnv
  let cmd ← match snap.old?, state.previous, state.cursor with
    | some old, some previous, _ =>
      unless plainTheorem old.stx do throwUnsupportedSyntax
      let some cmd := commandAt? previous old.stx | throwUnsupportedSyntax
      pure cmd
    | none, _, some cursor =>
      unless ctx.cmdPos == cursor.position && cursor.contract.all (sameContract env) do throwUnsupportedSyntax
      pure cursor.command
    | _, _, _ => throwUnsupportedSyntax
  let name := scope.currNamespace ++ stx[1][1][0].getId
  let oldEnv := cmd.elabSnap.resultSnap.get.cmdState.env
  let some value := theoremOf oldEnv name | throwUnsupportedSyntax
  if cmd.stx != stx || snap.old?.isSome then
    unless cmd.stx[1][1] == stx[1][1] && cmd.stx[1][2] == stx[1][2] do throwUnsupportedSyntax
    cache.set { count := state.count, cursor := following? cmd stx (some value.toConstantVal) }
    throwUnsupportedSyntax
  unless !env.contains name do throwUnsupportedSyntax
  let some (vis, deps1) := collectMissing env oldEnv value.type {} #[] | throwUnsupportedSyntax
  let some (_, deps) := collectMissing env oldEnv value.value vis deps1 | throwUnsupportedSyntax
  for dep in deps do
    match dep with
    | .thmInfo t => liftCoreM <| addDecl (.thmDecl t)
    | .defnInfo d => liftCoreM <| addDecl (.defnDecl d)
    | _ => throwUnsupportedSyntax
  liftCoreM <| addDecl (.thmDecl value)
  addDeclarationRangesForBuiltin name ⟨stx[0]⟩ stx[1]
  cache.set { count := state.count + 1, cursor := following? cmd stx none }

private partial def lints (tree : Language.SnapshotTree) (cmd : Option Syntax)
    (acc : Array (Option Syntax × MessageLog)) : Array (Option Syntax × MessageLog) :=
  tree.children.foldl (init := acc.push (cmd, tree.element.diagnostics.msgLog)) fun entries child =>
    lints child.get (child.stx? <|> cmd) entries

private def mountedImports : IO (NameMap ImportArtifacts) := do
  let root : System.FilePath := "/project"
  let mut arts : NameMap ImportArtifacts := {}
  for path in ← root.walkDir do
    if path.extension != some "olean" then continue
    if ← (path.withExtension "olean.private").pathExists then continue
    let name ← moduleNameOfFileName path (some root)
    let sig := path.withExtension "ir.sig"
    let ir := path.withExtension "ir"
    let parts := if ← sig.pathExists then #[sig, ir] else #[]
    arts := arts.insert name (.ofArrays #[#[path], parts])
  return arts

private def elaborate (importArts : NameMap ImportArtifacts) (path source : String) (name : Name) (old : Option Language.Lean.InitialSnapshot) (exportModule : Bool) :
    IO (Language.Lean.InitialSnapshot × Option Environment) := do
  let input := Parser.mkInputContext source path
  let opts := Elab.async.set {} true
  let snap ← Language.Lean.process (fun header => pure (.ok {
    imports := header.imports, isModule := header.isModule, mainModuleName := name, opts, importArts
  })) old { input with }
  let tree := Language.toSnapshotTree snap
  if ← tree.runAndReport opts true then return (snap, none)
  let some state := Language.Lean.waitForFinalCmdState? snap | return (snap, none)
  let mut env := state.env
  let tasks := Language.Lean.foldCmdSnaps? snap #[] fun acc cmd =>
    acc ++ cmd.elabSnap.resultSnap.get.codeQualityEntryTasks
  for task in tasks.getD #[] do
    env := Linter.codeQualityLogExt.modifyState env fun entries => entries ++ task.get
  if exportModule then
    let recorded ← Linter.recordLints input.fileMap env (lints tree none #[])
    return (snap, some recorded)
  return (snap, some env)

private def ownerOf (name : Name) : CoreM (Option (Name × DeclarationRanges)) := do
  let mut current := name
  repeat
    if let some ranges ← findDeclarationRanges? current then
      return some (current, ranges)
    if current.isAnonymous then
      return none
    current := current.getPrefix
  return none

private def symbols (source : String) : CoreM Json := do
  let env ← getEnv
  let text := FileMap.ofString source
  let mut rows := #[]
  for decl in ← Compiler.LCNF.getLocalImpureDecls do
    let some (owner, ranges) ← ownerOf decl | continue
    let begin := (text.ofPosition ranges.range.pos).byteIdx
    let finish := (text.ofPosition ranges.range.endPos).byteIdx
    let (stem, init) := match getExportNameFor? env decl with
      | some (.str .anonymous s) => (s, "_init_" ++ s)
      | _ => (if decl == `main then "_lean_main" else getSymbolStem env decl, "_init_" ++ getSymbolStem env decl)
    for linkage in #[stem, init] do
      rows := rows.push (Json.mkObj [("linkage", toJson linkage), ("owner", toJson owner.toString), ("begin", toJson begin), ("end", toJson finish)])
  return Json.arr rows

private def declarations (source : String) : CoreM Json := do
  let env ← getEnv
  let text := FileMap.ofString source
  let mut rows := #[]
  for info in ← env.getLocalConstantInfos true do
    let some ranges ← findDeclarationRanges? info.name | continue
    let pos := ranges.selectionRange.pos
    let begin := (text.ofPosition ranges.range.pos).byteIdx
    let finish := (text.ofPosition ranges.range.endPos).byteIdx
    rows := rows.push (Json.mkObj [
      ("name", toJson info.name.toString), ("type", toJson (toString info.toConstantVal.type)),
      ("body", toJson (info.toConstantInfo.value? (allowOpaque := true) |>.map toString |>.getD "")),
      ("theorem", toJson (info.kind == .thm)), ("line", toJson pos.line), ("column", toJson (pos.column + 1)),
      ("offset", toJson (text.ofPosition pos).byteIdx), ("begin", toJson begin), ("end", toJson finish)])
  return Json.arr rows

private def runtimeDecls : CoreM Json := do
  let env ← getEnv
  let names ← Compiler.LCNF.getLocalImpureDecls
  let (_, external) ← Compiler.LCNF.collectUsedDecls names
  let mut rows := #[toJson (env.header.isModule, env.header.imports.map fun i => toString i.module)]
  for sig in external do
    let params := sig.params.map fun p => (toString p.type, p.borrow)
    let attr := (getExternAttrData? env sig.name).map fun a => a.entries.map fun
      | .adhoc n => ("adhoc", n.toString, "")
      | .inline n pattern => ("inline", n.toString, pattern)
      | .standard n fn => ("standard", n.toString, fn)
      | .opaque => ("opaque", "", "")
    rows := rows.push (toJson (sig.name.toString, toString sig.type, params, attr, getExportNameFor? env sig.name |>.map Name.toString))
  for name in names do
    let some decl ← Compiler.LCNF.getLocalImpureDecl? name
      | throwError "missing runtime declaration {name}"
    let lowered ← Compiler.LCNF.ppDecl' decl .impure
    rows := rows.push (toJson (name.toString, getExportNameFor? env name |>.map Name.toString, isMarkedMeta env name, lowered.pretty))
  return Json.arr rows

private def moduleProducts (env : Environment) (writeIR exported : Bool) :
    IO (Array (String × ByteArray)) := do
  let mut products := #[]
  writeModule env "/out/module.olean" (writeIR := writeIR)
  for suffix in #[".olean", ".olean.private", ".olean.server", ".ir", ".ir.sig"] do
    let file : System.FilePath := "/out/module" ++ suffix
    if ← file.pathExists then
      unless exported && (suffix == ".olean.private" || suffix == ".olean.server") do
        products := products.push (suffix, ← IO.FS.readBinFile file)
      IO.FS.removeFile file
  return products

private def productsOf (path source : String) (env : Environment) (emit : Bool) :
    IO (Array (String × ByteArray)) := do
  let mut products := #[]
  let index ← (declarations source).toIO' { fileName := path, fileMap := FileMap.ofString source } { env }
  products := products.push (".decls", index.compress.toUTF8)
  if emit then
    let ir ← runtimeDecls.toIO' { fileName := path, fileMap := default } { env }
    products := products.push (".runtime", ir.compress.toUTF8)
    let map ← (symbols source).toIO' { fileName := path, fileMap := FileMap.ofString source } { env }
    products := products.push (".map", map.compress.toUTF8)
  return products

private def serve (path : String) : IO UInt32 := do
  let cache ← IO.mkRef ({} : Replay)
  Elab.addBuiltinIncrementalElab `Fughetta.replayTheorem
  Elab.Command.commandElabAttribute.addBuiltin ``Parser.Command.declaration `Fughetta.replayTheorem (replayTheorem cache)
  let importArts ← mountedImports
  let input ← IO.getStdin
  let out ← IO.getStdout
  let mut old := none
  let mut pending : Option Environment := none
  repeat
    let line ← input.getLine
    if line.isEmpty then return 0
    let name ← moduleNameOfFileName path (some "/project")
    if line == "export\n" || line == "full\n" then
      let some env := pending | throw (IO.userError "no pending Lean module")
      let some snap := old | throw (IO.userError "no pending Lean snapshot")
      let some state := Language.Lean.waitForFinalCmdState? snap | throw (IO.userError "no final command state")
      let products ← moduleProducts env (!Compiler.compiler.postponeCompile.get state.scopes[0]!.opts) (line == "export\n")
      pending := none
      let sizes := products.map fun (suffix, bytes) => Json.mkObj [("suffix", toJson suffix), ("size", toJson bytes.size)]
      out.putStrLn (Json.mkObj [("messages", toJson ""), ("products", Json.arr sizes), ("reused", toJson 0)]).compress
      for (_, bytes) in products do
        out.write bytes
      out.flush
      continue
    if line == "generate\n" then
      let some env := pending | throw (IO.userError "no pending runtime declarations")
      let code ← (Compiler.LCNF.emitC name).toIO' { fileName := path, fileMap := default } { env }
      pending := none
      let bytes := code.toUTF8
      let file := Json.mkObj [("suffix", toJson ".c"), ("size", toJson bytes.size)]
      out.putStrLn (Json.mkObj [("messages", toJson ""), ("products", Json.arr #[file]), ("reused", toJson 0)]).compress
      out.write bytes
      out.flush
      continue
    pending := none
    let source ← IO.FS.readFile path
    let emit := line == "emit\n"
    let exportModule := line == "module\n"
    let (messages, (snap, env)) ← IO.FS.withIsolatedStreams <| elaborate importArts path source name old exportModule
    old := some snap
    let reused := (← cache.get).count
    cache.set { previous := if env.isSome && messages.isEmpty then old else none }
    let products ← match env with
      | some value => productsOf path source value emit
      | none => pure #[]
    if emit || exportModule then pending := env
    let sizes := products.map fun (suffix, bytes) => Json.mkObj [("suffix", toJson suffix), ("size", toJson bytes.size)]
    out.putStrLn (Json.mkObj [("messages", toJson messages), ("products", toJson sizes), ("reused", toJson reused)]).compress
    for (_, bytes) in products do
      out.write bytes
    out.flush
  return 0

private partial def form (stx : Syntax) (map : FileMap) : Json := Id.run do
  match stx with
  | .missing => return .null
  | .node _ kind args => return Json.arr <| #[toJson kind.toString] ++ args.map (form · map)
  | .ident _ raw _ _ => return token raw.toString
  | .atom _ value => return token value
where
  token (value : String) : Json := Id.run do
    let offset := (stx.getPos?.getD 0)
    let pos := map.toPosition offset
    return toJson (offset.byteIdx, pos.line, pos.column, value)

private def commands (env : Environment) (source path : String) : IO Json := do
  let header := ParseImports.main source (ParseImports.whitespace source {})
  if let some error := header.error? then
    throw (IO.userError s!"{path}: {error}")
  let input := Parser.mkInputContext source path
  let (head, initial, messages) ← Parser.parseHeader input
  let mut state := initial
  let mut log := messages
  let mut rows := #[]
  let mut lastSignature : Option String := none
  repeat
    let (stx, next, messages) := Parser.parseCommand input { env, options := {} } state log
    if Parser.isTerminalCommand stx then
      log := messages
      break
    lastSignature := if header.isModule && plainTheorem stx then
      some (form (stx.setArg 1 (stx[1].setArg 3 Syntax.missing)) input.fileMap).compress
      else none
    rows := rows.push (form stx input.fileMap).compress
    state := next
    log := messages
  if log.hasErrors then
    let issues ← log.toList.mapM fun m => m.toString
    throw (IO.userError (String.intercalate "\n" issues))
  let exportedOnly := header.isModule && !(header.imports.any fun item => item.importAll)
  return Json.mkObj [("header", toJson (form head input.fileMap).compress), ("commands", toJson rows), ("last_signature", toJson lastSignature),
    ("modules", toJson (header.imports.map fun item => item.module.toString)), ("exported", toJson exportedOnly)]

unsafe def main (arguments : List String) : IO UInt32 := do
  let [mode, path] := arguments | throw (IO.userError "expected a mode and source path")
  initSearchPath (← findSysroot)
  enableInitializersExecution
  if mode == "commands" then
    let env ← importModules #[{ module := `Init }] {} (loadExts := true)
    let input ← IO.getStdin
    let output ← IO.getStdout
    repeat
      let line ← input.getLine
      if line.isEmpty then return 0
      let request ← IO.ofExcept (Json.parse line)
      let requestId ← IO.ofExcept (request.getObjVal? "request_id")
      let source ← IO.ofExcept (request.getObjValAs? String "params")
      let result ← try
          pure <| Json.mkObj [("tree", ← commands env source path)]
        catch ex =>
          pure <| Json.mkObj [("error", toJson ex.toString)]
      output.putStrLn (Json.mkObj [("request_id", requestId), ("result", result)]).compress
      output.flush
  if mode != "serve" then throw (IO.userError "unknown Lean operation")
  serve path
