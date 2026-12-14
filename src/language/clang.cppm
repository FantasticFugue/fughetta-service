module;
#include <clang/AST/ASTContext.h>
#include <clang/Serialization/ASTWriter.h>
#include <clang/Lex/Lexer.h>
#include <clang/Lex/PreprocessorOptions.h>
#include <clang/AST/Decl.h>
#include <clang/Basic/FileManager.h>
#include <clang/Basic/SourceManager.h>
#include <clang/CodeGen/CodeGenAction.h>
#include <clang/CodeGen/ModuleBuilder.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Frontend/FrontendActions.h>
#include <clang/Frontend/MultiplexConsumer.h>
#include <clang/Index/IndexDataConsumer.h>
#include <clang/Index/IndexingAction.h>
#include <clang/UnifiedSymbolResolution/USRGeneration.h>
#include <clang/Tooling/Tooling.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/VirtualFileSystem.h>
#include <llvm/ADT/StringSet.h>

module compiler:clang;
import :bridge;

namespace compiler {
void partition(llvm::Module& module, fragments& result, const std::shared_ptr<llvm::LLVMContext>& context);
namespace {
using namespace clang;
constexpr llvm::StringLiteral root("/__fughetta__/");

auto relative(llvm::StringRef path) -> std::string {
    path.consume_front(root);
    return path.str();
}

auto canonical(const llvm::Twine& path) -> llvm::SmallString<256> {
    llvm::SmallString<256> name;
    path.toVector(name);
    if (!llvm::sys::path::is_absolute(name))
        llvm::sys::path::make_absolute(root, name);
    llvm::sys::path::remove_dots(name, true);
    return name;
}

class view final : public llvm::vfs::InMemoryFileSystem {
    session& sink_;
    llvm::StringSet<> seen_, opened_;

    auto fetch(const llvm::Twine& path) -> llvm::StringRef {
        auto name = canonical(path);
        const auto [position, inserted] = seen_.insert(name.str());
        const auto key = position->getKey();
        if (inserted) {
            const auto [kind, bytes] = compiler::load(sink_, name.str());
            if (kind == entry::file)
                addFile(key, 0, llvm::MemoryBuffer::getMemBuffer(bytes, key));
            else if (kind == entry::directory)
                addFile(key, 0, llvm::MemoryBuffer::getMemBufferCopy("", key), {}, {}, llvm::sys::fs::file_type::directory_file);
        }
        return key;
    }

public:
    explicit view(session& callbacks) : sink_(callbacks) {}
    auto getCurrentWorkingDirectory() const -> llvm::ErrorOr<std::string> override { return root.str(); }
    auto status(const llvm::Twine& path) -> llvm::ErrorOr<llvm::vfs::Status> override { return InMemoryFileSystem::status(fetch(path)); }
    auto exists(const llvm::Twine& path) -> bool override { return bool(status(path)); }
    auto openFileForRead(const llvm::Twine& path) -> llvm::ErrorOr<std::unique_ptr<llvm::vfs::File>> override {
        const auto key = fetch(path);
        auto file = InMemoryFileSystem::openFileForRead(key);
        if (file && key.starts_with(root) && opened_.insert(key).second)
            compiler::opened(sink_, relative(key));
        return file;
    }
};

struct messages final : DiagnosticConsumer {
    session& sink;
    explicit messages(session& callbacks) : sink(callbacks) {}
    std::optional<std::reference_wrapper<const LangOptions>> lang;
    void BeginSourceFile(const LangOptions& opts, const Preprocessor*) override { lang = opts; }
    void EndSourceFile() override { lang.reset(); }
    void HandleDiagnostic(DiagnosticsEngine::Level level, const Diagnostic& d) override {
        DiagnosticConsumer::HandleDiagnostic(level, d);
        llvm::SmallString<256> text;
        d.FormatDiagnostic(text);
        std::string path;
        std::uint32_t line = 0, column = 0, offset = 0, end = 0;
        if (d.hasSourceManager() && d.getLocation().isValid()) {
            auto& sm = d.getSourceManager();
            const auto loc = sm.getExpansionLoc(d.getLocation());
            path = relative(sm.getFilename(loc));
            line = sm.getSpellingLineNumber(loc);
            column = sm.getSpellingColumnNumber(loc);
            offset = sm.getFileOffset(loc);
            end = offset + (lang ? Lexer::MeasureTokenLength(loc, sm, lang->get()) : 0);
        }
        compiler::diagnose(sink, {path, line, column}, offset, end,
                           level >= DiagnosticsEngine::Error     ? semantics::level::error
                           : level == DiagnosticsEngine::Warning ? semantics::level::warning
                                                                 : semantics::level::note,
                           text.c_str());
    }
};

struct symbols final : index::IndexDataConsumer {
    session& sink;
    SourceManager& sm;
    bool index_symbols;
    symbols(session& callbacks, SourceManager& manager, bool collect) : sink(callbacks), sm(manager), index_symbols(collect) {}
    void link(const Decl& decl, llvm::StringRef from) {
        const auto target = sm.getExpansionLoc(decl.getLocation());
        if (target.isInvalid())
            return;
        const auto file = sm.getFilename(target);
        if (file.empty() || (file == from && decl.getDeclContext() && decl.getDeclContext()->isFunctionOrMethod()))
            return;
        const auto target_path = canonical(file);
        if (target_path.str().starts_with(root))
            compiler::reference(sink, relative(target_path), sm.getFileOffset(target));
    }
    auto handleDeclOccurrence(const Decl* decl, index::SymbolRoleSet roles, llvm::ArrayRef<index::SymbolRelation> relations, SourceLocation loc,
                              ASTNodeInfo node) -> bool override {
        const auto* named = llvm::dyn_cast<NamedDecl>(decl);
        if (!named || loc.isInvalid())
            return true;
        loc = sm.getExpansionLoc(loc);
        auto path = sm.getFilename(loc);
        if (path.empty() || (llvm::sys::path::is_absolute(path) && !path.starts_with(root)))
            return true;
        const bool reference = roles & static_cast<index::SymbolRoleSet>(index::SymbolRole::Reference);
        if (reference) {
            link(*decl, path);
            if (node.OrigD && node.OrigD != decl)
                link(*node.OrigD, path);
        }
        constexpr auto dependencies = static_cast<index::SymbolRoleSet>(index::SymbolRole::RelationSpecializationOf) |
                                      static_cast<index::SymbolRoleSet>(index::SymbolRole::RelationOverrideOf);
        for (const auto& relation : relations)
            if ((relation.Roles & dependencies) && relation.RelatedSymbol)
                link(*relation.RelatedSymbol, path);
        if (!index_symbols)
            return true;
        llvm::SmallString<128> usr;
        if (index::generateUSRForDecl(decl, usr))
            return true;
        const auto* value = llvm::dyn_cast<ValueDecl>(decl);
        auto type = value ? value->getType().getAsString(decl->getASTContext().getPrintingPolicy()) : decl->getDeclKindName();
        const auto role = roles & static_cast<index::SymbolRoleSet>(index::SymbolRole::Definition)    ? "definition"
                          : roles & static_cast<index::SymbolRoleSet>(index::SymbolRole::Declaration) ? "declaration"
                                                                                                      : "reference";
        const auto file = relative(canonical(path));
        compiler::occurrence(sink, {file, sm.getSpellingLineNumber(loc), sm.getSpellingColumnNumber(loc), sm.getFileOffset(loc)}, usr.str(),
                             named->getQualifiedNameAsString(), type, role);
        return true;
    }
};

class interface_writer final : public PCHGenerator {
    session& sink_;

public:
    interface_writer(CompilerInstance& ci, session& callbacks)
        : PCHGenerator(ci.getPreprocessor(), ci.getModuleCache(), "/__modules__/interface.pcm", "", std::make_shared<PCHBuffer>(), ci.getCodeGenOpts(), {},
                       false, false, false, true),
          sink_(callbacks) {}
    auto getEmittingModule(ASTContext& ctx) -> Module* override { return ctx.getCurrentNamedModule(); }
    void HandleTranslationUnit(ASTContext& ctx) override {
        if (!ctx.getCurrentNamedModule() || ctx.getDiagnostics().hasErrorOccurred())
            return;
        PCHGenerator::HandleTranslationUnit(ctx);
        if (hasEmittedPCH())
            compiler::write(sink_, product::interface_data, std::string_view{getPCH().data(), getPCH().size()});
    }
};

class snapshot_writer final : public PCHGenerator {
    session& sink_;

public:
    snapshot_writer(CompilerInstance& ci, session& callbacks)
        : PCHGenerator(ci.getPreprocessor(), ci.getModuleCache(), "/__modules__/query.ast", "", std::make_shared<PCHBuffer>(), ci.getCodeGenOpts(), {}, false,
                       false),
          sink_(callbacks) {}
    auto getEmittingModule(ASTContext&) -> Module* override { return nullptr; }
    void HandleTranslationUnit(ASTContext& ctx) override {
        if (ctx.getDiagnostics().hasErrorOccurred())
            return;
        PCHGenerator::HandleTranslationUnit(ctx);
        if (hasEmittedPCH())
            compiler::write(sink_, product::snapshot, std::string_view{getPCH().data(), getPCH().size()});
    }
};

template <class base> class action final : public base {
    session& sink_;
    bool interface_unit_, snapshot_, index_symbols_, building_preamble_;
    unsigned preamble_bytes_;

public:
    action(session& callbacks, request job)
        : sink_(callbacks), interface_unit_(job.interface_unit), snapshot_(job.snapshot), index_symbols_(job.index_symbols),
          building_preamble_(job.building_preamble), preamble_bytes_(job.preamble_bytes) {}
    auto BeginInvocation(CompilerInstance& ci) -> bool override {
        auto& pp = ci.getPreprocessorOpts();
        if (building_preamble_) {
            const auto path = ci.getFrontendOpts().Inputs.front().getFile();
            const auto [kind, bytes] = compiler::load(sink_, path);
            if (kind != entry::file)
                return false;
            pp.addRemappedFile(path, llvm::MemoryBuffer::getMemBufferCopy(bytes, path).release());
            pp.GeneratePreamble = true;
        }
        if (preamble_bytes_) {
            pp.ImplicitPCHInclude = "/__modules__/prefix.pch";
            pp.PrecompiledPreambleBytes = {preamble_bytes_, true};
        }
        return base::BeginInvocation(ci);
    }
    auto CreateASTConsumer(CompilerInstance& ci, llvm::StringRef path) -> std::unique_ptr<ASTConsumer> override {
        index::IndexingOptions opts;
        opts.SystemSymbolFilter = index::IndexingOptions::SystemSymbolFilterKind::None;
        opts.IndexFunctionLocals = true;
        opts.IndexImplicitInstantiation = true;
        auto indexing =
            index::createIndexingASTConsumer(std::make_shared<symbols>(sink_, ci.getSourceManager(), index_symbols_), opts, ci.getPreprocessorPtr());
        if (!snapshot_ && !interface_unit_ && std::is_same_v<base, SyntaxOnlyAction>)
            return indexing;
        std::vector<std::unique_ptr<ASTConsumer>> consumers;
        consumers.reserve(3);
        consumers.push_back(std::move(indexing));
        if (snapshot_)
            consumers.push_back(std::make_unique<snapshot_writer>(ci, sink_));
        if (interface_unit_)
            consumers.push_back(std::make_unique<interface_writer>(ci, sink_));
        if constexpr (std::is_same_v<base, EmitLLVMOnlyAction>) {
            ci.getCodeGenOpts().ClearASTBeforeBackend = false;
            consumers.push_back(base::CreateASTConsumer(ci, path));
        }
        return std::make_unique<MultiplexConsumer>(std::move(consumers));
    }
    void EndSourceFileAction() override {
        if constexpr (std::is_same_v<base, EmitLLVMOnlyAction>)
            if (auto* generator = this->getCodeGenerator(); generator && generator->GetModule()) {
                auto& sm = this->getCompilerInstance().getSourceManager();
                for (const auto& value : generator->GetModule()->global_values()) {
                    if (value.isDeclaration() || !value.hasName() || value.hasLocalLinkage() || value.hasAppendingLinkage())
                        continue;
                    const auto* decl = generator->GetDeclForMangledName(value.getName());
                    location at{};
                    std::string path;
                    if (decl && decl->getLocation().isValid()) {
                        const auto loc = sm.getExpansionLoc(decl->getLocation());
                        if (const auto file = sm.getFilename(loc); !file.empty() && canonical(file).str().starts_with(root)) {
                            path = relative(canonical(file));
                            at = {path, sm.getSpellingLineNumber(loc), sm.getSpellingColumnNumber(loc), sm.getFileOffset(loc)};
                        }
                    }
                    compiler::define(sink_, value.getName(), at);
                }
            }
        base::EndSourceFileAction();
        if constexpr (std::is_same_v<base, EmitLLVMOnlyAction>) {
            const std::shared_ptr<llvm::LLVMContext> context{this->takeLLVMContext()};
            if (auto ir = this->takeModule())
                compiler::partition(*ir, compiler::output_fragments(sink_), context);
        }
    }
};
}

auto filesystem(session& sink) -> llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem> { return llvm::makeIntrusiveRefCnt<view>(sink); }
auto diagnostics(session& sink) -> std::unique_ptr<clang::DiagnosticConsumer> { return std::make_unique<messages>(sink); }

auto compile(session& callbacks, request job) -> bool {
    std::vector<std::string> command(job.arguments.begin(), job.arguments.end());
    command.insert(command.end(), {"-fsyntax-only", "-fno-implicit-modules", "-fmodules-reduced-bmi", "-g0", "--", root.str().append(job.path)});
    auto fs = llvm::makeIntrusiveRefCnt<view>(callbacks);
    auto files = llvm::makeIntrusiveRefCnt<FileManager>(FileSystemOptions{}, fs);
    messages diagnostics(callbacks);
    std::unique_ptr<FrontendAction> frontend;
    if (job.emit)
        frontend = std::make_unique<action<EmitLLVMOnlyAction>>(callbacks, job);
    else
        frontend = std::make_unique<action<SyntaxOnlyAction>>(callbacks, job);
    tooling::ToolInvocation invocation(std::move(command), std::move(frontend), files.get());
    invocation.setDiagnosticConsumer(&diagnostics);
    return invocation.run();
}

void generate(std::string_view bitcode, emission& result) {
    static const bool unavailable = llvm::InitializeNativeTarget() || llvm::InitializeNativeTargetAsmPrinter() || llvm::InitializeNativeTargetAsmParser();
    const auto fail = [&](const std::string& error) { compiler::write(result, product::error, error); };
    if (unavailable)
        return fail("expected the llvm native target");
    llvm::LLVMContext context;
    auto module = llvm::parseBitcodeFile(llvm::MemoryBufferRef(bitcode, "unit"), context);
    if (!module)
        return fail("expected valid llvm bitcode: " + llvm::toString(module.takeError()));
    const auto& triple = (*module)->getTargetTriple();
    std::string error;
    const auto* target = llvm::TargetRegistry::lookupTarget(triple, error);
    if (!target)
        return fail(std::format("expected an llvm target for {}: {}", triple.str(), error));
    for (const auto& value : (*module)->global_values())
        if (value.isDeclaration() && value.hasName() && !value.use_empty() &&
            !(llvm::isa<llvm::Function>(value) && llvm::cast<llvm::Function>(value).isIntrinsic()))
            compiler::external(result, value.getName());
    thread_local std::unique_ptr<llvm::TargetMachine> machine;
    if (!machine || machine->getTargetTriple() != triple)
        machine.reset(target->createTargetMachine(triple, "generic", "", {}, llvm::Reloc::PIC_, {}, llvm::CodeGenOptLevel::None));
    llvm::legacy::PassManager passes;
    llvm::SmallVector<char> object;
    llvm::raw_svector_ostream stream(object);
    if (!machine || machine->addPassesToEmitFile(passes, stream, nullptr, llvm::CodeGenFileType::ObjectFile))
        return fail("expected llvm to emit an object for " + triple.str());
    passes.run(**module);
    compiler::write(result, product::object, std::string_view{object.data(), object.size()});
}
}
