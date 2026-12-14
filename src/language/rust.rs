#![feature(rustc_private)]

extern crate rustc_driver;
extern crate rustc_hir;
extern crate rustc_interface;
extern crate rustc_middle;
extern crate rustc_span;
extern crate serde_json;

use rustc_driver::{Callbacks, Compilation};
use rustc_hir::{
    Expr, ExprKind,
    def::DefKind,
    def_id::{CRATE_DEF_ID, DefId},
    intravisit::{self, Visitor},
};
use rustc_interface::interface::{Compiler, Config};
use rustc_middle::{
    mono::MonoItem,
    ty::{
        GenericArg, GenericArgsRef, GenericParamDefKind, Instance, Ty, TyCtxt, TypeckResults,
        TypingEnv,
    },
};
use rustc_span::Span;
use rustc_span::source_map::{FileLoader, RealFileLoader};
use std::{
    io::{self, Write},
    path::{Path, PathBuf},
    process::ExitCode,
    sync::Arc,
};

struct Sources;

impl Sources {
    fn observe(path: &Path, kind: &str) {
        if let Ok(local) = path.strip_prefix("/project") {
            println!("{kind} {}", serde_json::to_string(local).unwrap());
        }
    }
}

impl FileLoader for Sources {
    fn file_exists(&self, path: &Path) -> bool {
        Self::observe(path, "exists");
        RealFileLoader.file_exists(path)
    }
    fn read_file(&self, path: &Path) -> io::Result<String> {
        let text = RealFileLoader.read_file(path);
        Self::observe(path, if text.is_ok() { "source" } else { "exists" });
        text
    }
    fn read_binary_file(&self, path: &Path) -> io::Result<Arc<[u8]>> {
        if path.starts_with("/project") {
            return Err(io::Error::other(
                "binary project inputs have no declaration semantics",
            ));
        }
        RealFileLoader.read_binary_file(path)
    }
    fn current_directory(&self) -> io::Result<PathBuf> {
        RealFileLoader.current_directory()
    }
}

enum Operation {
    Crate,
    Lookup(String),
    Bounds(String),
    Instantiate(String),
}

struct Driver {
    operation: Operation,
    emit: bool,
    encode_mir: bool,
}

struct Located {
    path: String,
    line: usize,
    column: usize,
    offset: u32,
}

fn locate(tcx: TyCtxt<'_>, at: Span) -> Option<Located> {
    if at.is_dummy() {
        return None;
    }
    let pos = at.source_callsite().lo();
    let loc = tcx.sess.source_map().lookup_char_pos(pos);
    let file = loc.file.name.clone().into_local_path()?;
    let path = file
        .strip_prefix("/project")
        .ok()?
        .to_str()?
        .trim_start_matches('/')
        .to_owned();
    Some(Located {
        path,
        line: loc.line,
        column: loc.col.0 + 1,
        offset: loc.file.original_relative_byte_pos(pos).0,
    })
}

fn record(tcx: TyCtxt<'_>, id: DefId, at: Span, role: &str, ty: String, identity: Option<&str>) {
    if !id.is_local() {
        return;
    }
    let Some(at) = locate(tcx, at) else {
        return;
    };
    let name = tcx.def_path_str(id);
    let identity = identity.map_or_else(|| format!("{:?}", tcx.def_path_hash(id)), str::to_owned);
    let item = serde_json::json!({"path":at.path, "line":at.line, "column":at.column, "identity":identity, "name":name, "type":ty, "role":role, "offset":at.offset});
    println!("symbol {item}");
}

struct Body<'tcx> {
    tcx: TyCtxt<'tcx>,
    types: &'tcx TypeckResults<'tcx>,
}

impl<'tcx> Visitor<'tcx> for Body<'tcx> {
    fn visit_expr(&mut self, expr: &'tcx Expr<'tcx>) {
        let target = match expr.kind {
            ExprKind::Path(ref path) => self
                .types
                .qpath_res(path, expr.hir_id)
                .opt_def_id()
                .map(|id| (id, expr.span)),
            ExprKind::MethodCall(segment, ..) => self
                .types
                .type_dependent_def_id(expr.hir_id)
                .map(|id| (id, segment.ident.span)),
            _ => None,
        };
        if let Some((id, span)) = target {
            record(
                self.tcx,
                id,
                span,
                "reference",
                self.types.expr_ty(expr).to_string(),
                None,
            );
        }
        intravisit::walk_expr(self, expr);
    }
}

fn resolve(tcx: TyCtxt<'_>, path: &str) -> Vec<DefId> {
    let path = path.trim_start_matches("::");
    let path = path.strip_prefix("crate::").unwrap_or(path);
    let mut current = vec![CRATE_DEF_ID.to_def_id()];
    for name in path.split("::") {
        let mut next = Vec::new();
        for module in current {
            if !matches!(
                tcx.def_kind(module),
                DefKind::Mod | DefKind::Trait | DefKind::Enum
            ) {
                continue;
            }
            let children = module.as_local().map_or_else(
                || tcx.module_children(module),
                |id| tcx.module_children_local(id),
            );
            next.extend(children.iter().filter_map(|item| {
                if item.ident.name.as_str() == name {
                    item.res.opt_def_id()
                } else {
                    None
                }
            }));
        }
        next.sort_unstable_by_key(|id| tcx.def_path_hash(*id));
        next.dedup();
        current = next;
    }
    current
}

fn type_argument<'tcx>(tcx: TyCtxt<'tcx>, name: &str) -> Option<Ty<'tcx>> {
    let types = &tcx.types;
    Some(match name {
        "()" => types.unit,
        "bool" => types.bool,
        "char" => types.char,
        "str" => types.str_,
        "isize" => types.isize,
        "i8" => types.i8,
        "i16" => types.i16,
        "i32" => types.i32,
        "i64" => types.i64,
        "i128" => types.i128,
        "usize" => types.usize,
        "u8" => types.u8,
        "u16" => types.u16,
        "u32" => types.u32,
        "u64" => types.u64,
        "u128" => types.u128,
        "f32" => types.f32,
        "f64" => types.f64,
        _ => {
            let targets = resolve(tcx, name);
            let mut types = targets.into_iter().filter(|id| {
                matches!(
                    tcx.def_kind(*id),
                    DefKind::Struct | DefKind::Enum | DefKind::Union | DefKind::TyAlias
                ) && tcx.generics_of(*id).count() == 0
            });
            let id = types.next()?;
            if types.next().is_some() {
                return None;
            }
            tcx.type_of(id).instantiate_identity().skip_normalization()
        }
    })
}

fn definition(tcx: TyCtxt<'_>, id: DefId) {
    let span = tcx.def_ident_span(id).unwrap_or_else(|| tcx.def_span(id));
    let kind = tcx.def_kind(id);
    let ty = if matches!(kind, DefKind::Fn | DefKind::AssocFn) {
        tcx.fn_sig(id)
            .instantiate_identity()
            .skip_normalization()
            .to_string()
    } else {
        kind.descr(id).to_owned()
    };
    let role = if matches!(kind, DefKind::Fn | DefKind::AssocFn) && tcx.generics_of(id).count() != 0
    {
        "template"
    } else {
        "definition"
    };
    record(tcx, id, span, role, ty, None);
}

fn references(tcx: TyCtxt<'_>, id: DefId) {
    let Some(owner) = id.as_local() else { return };
    if tcx.has_typeck_results(owner) && matches!(tcx.def_kind(id), DefKind::Fn | DefKind::AssocFn) {
        Body {
            tcx,
            types: tcx.typeck(owner),
        }
        .visit_body(tcx.hir_body_owned_by(owner));
    }
}

fn lookup(tcx: TyCtxt<'_>, name: &str) {
    for target in resolve(tcx, name).into_iter().filter(|id| id.is_local()) {
        definition(tcx, target);
    }
}

fn arguments<'tcx>(
    tcx: TyCtxt<'tcx>,
    name: &str,
) -> Result<(DefId, GenericArgsRef<'tcx>), &'static str> {
    let name = name.trim();
    let Some((path, list)) = name.split_once("::<") else {
        return Err("expected a generic function and concrete type arguments");
    };
    let Some(list) = list.strip_suffix('>') else {
        return Err("expected a closing '>' in rust generic arguments");
    };
    let mut targets = resolve(tcx, path)
        .into_iter()
        .filter(|id| id.is_local() && matches!(tcx.def_kind(*id), DefKind::Fn | DefKind::AssocFn));
    let id = targets.next().ok_or("rust function not found")?;
    if targets.next().is_some() {
        return Err("ambiguous rust function name");
    }
    let generics = tcx.generics_of(id);
    if generics.parent_count != 0 {
        return Err("expected a function without inherited generic parameters");
    }
    let mut arguments = list.split(',').map(str::trim).filter(|s| !s.is_empty());
    let mut values = Vec::<GenericArg<'tcx>>::with_capacity(generics.count());
    for parameter in &generics.own_params {
        values.push(match parameter.kind {
            GenericParamDefKind::Lifetime => tcx.lifetimes.re_static.into(),
            GenericParamDefKind::Type { .. } => {
                let name = arguments.next().ok_or("missing rust type argument")?;
                type_argument(tcx, name)
                    .ok_or("expected a primitive or nongeneric named rust type")?
                    .into()
            }
            GenericParamDefKind::Const { .. } => {
                return Err("const arguments are unavailable in this rust query");
            }
        });
    }
    if arguments.next().is_some() {
        return Err("too many rust type arguments");
    }
    Ok((id, tcx.mk_args(&values)))
}

fn instantiate<'tcx>(
    tcx: TyCtxt<'tcx>,
    (id, args): (DefId, GenericArgsRef<'tcx>),
) -> Result<(), &'static str> {
    let env = TypingEnv::fully_monomorphized();
    if tcx.mir_borrowck(id.expect_local()).is_err() {
        return Err("rust generic function body failed analysis");
    }
    let instance = Instance::try_resolve(tcx, env, id, args)
        .map_err(|_| "rust instance resolution failed")?
        .ok_or("rust function instance could not be resolved")?;
    let fact = serde_json::json!({"origin":format!("{:?}",tcx.def_path_hash(id)), "arguments":instance.to_string(), "linkage":tcx.symbol_name(instance).name});
    println!("instance {fact}");
    Ok(())
}

impl Callbacks for Driver {
    fn config(&mut self, config: &mut Config) {
        config.file_loader = Some(Box::new(Sources));
        config.opts.unstable_opts.always_encode_mir = self.encode_mir;
    }

    fn after_expansion<'tcx>(&mut self, _: &Compiler, tcx: TyCtxt<'tcx>) -> Compilation {
        if tcx.dcx().has_errors().is_none() {
            if matches!(self.operation, Operation::Crate) {
                return Compilation::Continue;
            }
            let mut resolved = std::collections::HashMap::new();
            loop {
                match &self.operation {
                    Operation::Crate => unreachable!(),
                    Operation::Lookup(name) => lookup(tcx, name),
                    Operation::Bounds(name) => match arguments(tcx, name) {
                        Ok(target) if tcx.instantiate_and_check_impossible_clauses(target) => {
                            println!(
                                "query error rust generic arguments do not satisfy the function bounds"
                            )
                        }
                        Ok(target) => {
                            let (id, args) = target;
                            let sig = tcx.instantiate_and_normalize_erasing_regions(
                                args,
                                TypingEnv::fully_monomorphized(),
                                tcx.fn_sig(id),
                            );
                            record(
                                tcx,
                                id,
                                tcx.def_ident_span(id).unwrap_or_else(|| tcx.def_span(id)),
                                "specialization",
                                sig.to_string(),
                                None,
                            );
                            resolved.insert(name.clone(), target);
                        }
                        Err(error) => println!("query error {error}"),
                    },
                    Operation::Instantiate(name) => {
                        let target = match resolved.remove(name) {
                            Some(target) => Ok(target),
                            None => arguments(tcx, name),
                        };
                        if let Err(error) = target.and_then(|target| instantiate(tcx, target)) {
                            println!("query error {error}");
                        }
                    }
                }
                if tcx.dcx().has_errors().is_some() {
                    break;
                }
                println!("query complete");
                std::io::stdout().flush().unwrap();
                let mut line = String::new();
                if std::io::stdin().read_line(&mut line).unwrap_or_default() == 0 {
                    break;
                }
                let Ok([kind, name]) = serde_json::from_str::<[String; 2]>(&line) else {
                    break;
                };
                self.operation = match kind.as_str() {
                    "lookup" => Operation::Lookup(name),
                    "bounds" => Operation::Bounds(name),
                    "instantiate" => Operation::Instantiate(name),
                    _ => break,
                };
            }
        }
        Compilation::Stop
    }

    fn after_analysis<'tcx>(&mut self, _: &Compiler, tcx: TyCtxt<'tcx>) -> Compilation {
        if tcx.dcx().has_errors().is_some() {
            return Compilation::Continue;
        }
        for owner in tcx.hir_body_owners() {
            let id = owner.to_def_id();
            if !matches!(tcx.def_kind(id), DefKind::Fn | DefKind::AssocFn) {
                continue;
            }
            definition(tcx, id);
            references(tcx, id);
        }
        if self.emit {
            let mut emitted = std::collections::BTreeSet::new();
            for unit in tcx.collect_and_partition_mono_items(()).codegen_units {
                for item in unit.items().keys() {
                    let instance = match *item {
                        MonoItem::Fn(instance) => instance,
                        MonoItem::Static(id) => Instance::mono(tcx, id),
                        MonoItem::GlobalAsm(_) => continue,
                    };
                    let id = instance.def_id();
                    let symbol = tcx.symbol_name(instance).name;
                    if !id.is_local() || !emitted.insert(symbol) {
                        continue;
                    }
                    if let Some(at) = locate(tcx, tcx.def_span(id)) {
                        let fact = serde_json::json!({"linkage":symbol, "path":at.path, "offset":at.offset});
                        println!("definition {fact}");
                    }
                    if matches!(item, MonoItem::Fn(_)) && !instance.args.is_empty() {
                        let fact = serde_json::json!({"origin":format!("{:?}",tcx.def_path_hash(id)), "arguments":instance.to_string(), "linkage":symbol});
                        println!("instance {fact}");
                    }
                }
            }
        }
        Compilation::Continue
    }
}

fn main() -> ExitCode {
    let mut args: Vec<_> = std::env::args().collect();
    let encode_mir = args
        .last()
        .is_some_and(|arg| arg == "--fughetta-encode-mir");
    if encode_mir {
        args.pop();
    }
    let operation = match args.get(args.len().saturating_sub(2)).map(String::as_str) {
        Some("--fughetta-lookup") => {
            let name = args.pop().unwrap();
            args.pop();
            Operation::Lookup(name)
        }
        Some("--fughetta-bounds") => {
            let name = args.pop().unwrap();
            args.pop();
            Operation::Bounds(name)
        }
        Some("--fughetta-instantiate") => {
            let name = args.pop().unwrap();
            args.pop();
            Operation::Instantiate(name)
        }
        _ => Operation::Crate,
    };
    let emit = args.iter().any(|arg| arg.contains("llvm-bc="));
    if !matches!(operation, Operation::Crate) {
        return rustc_driver::catch_with_exit_code(|| {
            rustc_driver::run_compiler(
                &args,
                &mut Driver {
                    operation,
                    emit,
                    encode_mir,
                },
            );
        });
    }
    loop {
        let mut line = String::new();
        if std::io::stdin().read_line(&mut line).unwrap() == 0 {
            return ExitCode::SUCCESS;
        }
        let changes: serde_json::Value = serde_json::from_str(&line).unwrap();
        for name in changes["removed"].as_array().unwrap() {
            std::fs::remove_file(name.as_str().unwrap()).unwrap();
        }
        for (name, text) in changes["files"].as_object().unwrap() {
            let path = std::path::Path::new(name);
            std::fs::create_dir_all(path.parent().unwrap()).unwrap();
            std::fs::write(path, text.as_str().unwrap()).unwrap();
        }
        let status = rustc_driver::catch_with_exit_code(|| {
            rustc_driver::run_compiler(
                &args,
                &mut Driver {
                    operation: Operation::Crate,
                    emit,
                    encode_mir,
                },
            );
        });
        if status != ExitCode::SUCCESS {
            let mut out = std::io::stdout().lock();
            writeln!(out, "products {{\"metadata\":0,\"bitcode\":0,\"failed\":true}}").unwrap();
            out.flush().unwrap();
            continue;
        }
        let metadata = std::fs::read("/out/project.rmeta").unwrap();
        let bitcode = if emit {
            std::fs::read("/out/project.bc").unwrap()
        } else {
            Vec::new()
        };
        let mut out = std::io::stdout().lock();
        let sizes = serde_json::json!({"metadata":metadata.len(), "bitcode":bitcode.len(), "failed":false});
        writeln!(out, "products {sizes}").unwrap();
        out.write_all(&metadata).unwrap();
        out.write_all(&bitcode).unwrap();
        out.flush().unwrap();
    }
}
