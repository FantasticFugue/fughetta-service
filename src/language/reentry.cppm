module;
#include <clang/AST/ASTConcept.h>
#include <clang/AST/ASTContext.h>
#include <clang/AST/DeclCXX.h>
#include <clang/AST/DeclTemplate.h>
#include <clang/Basic/FileManager.h>
#include <clang/Basic/SourceManager.h>
#include <clang/Frontend/ASTUnit.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Lex/HeaderSearchOptions.h>
#include <clang/Lex/Preprocessor.h>
#include <clang/Lex/Token.h>
#include <clang/Sema/Lookup.h>
#include <clang/Serialization/PCHContainerOperations.h>
#include <clang/UnifiedSymbolResolution/USRGeneration.h>
#include <llvm/ADT/StringSwitch.h>
#include <llvm/Support/VirtualFileSystem.h>

module compiler:reentry;
import :bridge;

namespace compiler {
auto filesystem(session& sink) -> llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem>;
auto diagnostics(session& sink) -> std::unique_ptr<clang::DiagnosticConsumer>;

namespace {
constexpr llvm::StringLiteral snapshot_path("/__modules__/query.ast");
constexpr llvm::StringLiteral project_root("/__fughetta__/");
}

class snapshot {
public:
    snapshot(session& sink, std::string_view bytes) {
        auto input = llvm::makeIntrusiveRefCnt<llvm::vfs::OverlayFileSystem>(filesystem(sink));
        auto overlay = llvm::makeIntrusiveRefCnt<llvm::vfs::InMemoryFileSystem>();
        overlay->addFile(snapshot_path, 0, llvm::MemoryBuffer::getMemBuffer(bytes, snapshot_path, false));
        input->pushOverlay(std::move(overlay));
        auto options = std::make_shared<clang::DiagnosticOptions>();
        auto messages = clang::CompilerInstance::createDiagnostics(*input, *options, diagnostics(sink).release());
        if (messages)
            ast_ = clang::ASTUnit::LoadFromASTFile(snapshot_path, containers_.getRawReader(), clang::ASTUnit::LoadEverything, std::move(input),
                                                   std::move(options), std::move(messages), clang::FileSystemOptions{}, clang::HeaderSearchOptions{});
    }

    auto get() const -> clang::ASTUnit* { return ast_.get(); }

private:
    clang::PCHContainerOperations containers_;
    std::unique_ptr<clang::ASTUnit> ast_;
};

struct instantiation {
    std::unique_ptr<snapshot> loaded;
    clang::SourceLocation at;
    clang::FunctionDecl* function;
    session& sink;
};

namespace {
using namespace clang;

auto point(ASTUnit& ast, SourceLocation fallback) -> SourceLocation {
    if (auto file = ast.getFileManager().getFileRef(ast.getOriginalSourceFileName()))
        if (const auto at = ast.getSourceManager().getLocForEndOfFile(ast.getSourceManager().translateFile(*file)); at.isValid())
            return at;
    return fallback;
}

auto scope(NamedDecl& decl) -> DeclContext* {
    if (auto* alias = llvm::dyn_cast<NamespaceAliasDecl>(&decl))
        return alias->getNamespace();
    if (auto* space = llvm::dyn_cast<NamespaceDecl>(&decl))
        return space;
    auto* tag = llvm::dyn_cast<TagDecl>(&decl);
    if (auto* alias = llvm::dyn_cast<TypedefNameDecl>(&decl))
        tag = alias->getUnderlyingType()->getAsTagDecl();
    if (tag && !tag->isDependentContext())
        return tag->getDefinition();
    return nullptr;
}

auto candidates(ASTUnit& ast, llvm::StringRef name) -> llvm::SmallVector<NamedDecl*> {
    auto& sema = ast.getSema();
    auto& context = ast.getASTContext();
    DeclContext* within = context.getTranslationUnitDecl();
    const auto at = point(ast, {});
    name.consume_front("::");
    if (name.empty() || name.ends_with("::"))
        return {};
    while (!name.empty()) {
        auto [part, tail] = name.split("::");
        if (part.empty() || part.contains(':'))
            return {};
        Token token;
        token.startToken();
        token.setKind(tok::raw_identifier);
        token.setRawIdentifierData(part.data());
        token.setLength(static_cast<std::uint32_t>(part.size()));
        const auto symbol = DeclarationName(ast.getPreprocessor().LookUpIdentifierInfo(token));
        LookupResult lookup{sema, symbol, at, Sema::LookupOrdinaryName};
        lookup.suppressDiagnostics();
        sema.LookupQualifiedName(lookup, within);
        if (lookup.isAmbiguous()) {
            sema.DiagnoseAmbiguousLookup(lookup);
            return {};
        }
        if (tail.empty())
            return {lookup.begin(), lookup.end()};
        if (!lookup.isSingleResult())
            return {};
        within = scope(*lookup.getFoundDecl()->getUnderlyingDecl());
        if (!within)
            return {};
        name = tail;
    }
    return {};
}

void emit(session& sink, const NamedDecl& decl, std::string_view role) {
    const auto& ctx = decl.getASTContext();
    const auto& sm = ctx.getSourceManager();
    const auto at = sm.getExpansionLoc(decl.getLocation());
    if (at.isInvalid())
        return;
    auto file = sm.getFilename(at);
    if (!file.consume_front(project_root))
        return;
    llvm::SmallString<128> usr;
    if (index::generateUSRForDecl(&decl, usr))
        return;
    auto* value = llvm::dyn_cast<ValueDecl>(&decl);
    if (const auto* templated = llvm::dyn_cast<FunctionTemplateDecl>(&decl))
        value = templated->getTemplatedDecl();
    const auto type = value ? value->getType().getAsString(ctx.getPrintingPolicy()) : decl.getDeclKindName();
    compiler::occurrence(sink, {file, sm.getSpellingLineNumber(at), sm.getSpellingColumnNumber(at), sm.getFileOffset(at)}, usr.str(),
                         decl.getQualifiedNameAsString(), type, role);
}

auto builtin(ASTContext& ctx, llvm::StringRef arg) -> QualType {
    return llvm::StringSwitch<QualType>(arg.trim())
        .Case("void", ctx.VoidTy)
        .Case("bool", ctx.BoolTy)
        .Case("char", ctx.CharTy)
        .Case("signed char", ctx.SignedCharTy)
        .Case("unsigned char", ctx.UnsignedCharTy)
        .Cases({"short", "short int", "signed short", "signed short int"}, ctx.ShortTy)
        .Cases({"unsigned short", "unsigned short int"}, ctx.UnsignedShortTy)
        .Cases({"int", "signed", "signed int"}, ctx.IntTy)
        .Cases({"unsigned", "unsigned int"}, ctx.UnsignedIntTy)
        .Cases({"long", "long int", "signed long", "signed long int"}, ctx.LongTy)
        .Cases({"unsigned long", "unsigned long int"}, ctx.UnsignedLongTy)
        .Cases({"long long", "long long int", "signed long long", "signed long long int"}, ctx.LongLongTy)
        .Cases({"unsigned long long", "unsigned long long int"}, ctx.UnsignedLongLongTy)
        .Case("wchar_t", ctx.WCharTy)
        .Case("char8_t", ctx.Char8Ty)
        .Case("char16_t", ctx.Char16Ty)
        .Case("char32_t", ctx.Char32Ty)
        .Case("float", ctx.FloatTy)
        .Case("double", ctx.DoubleTy)
        .Case("long double", ctx.LongDoubleTy)
        .Default({});
}

void error(session& sink, std::string_view reason) { compiler::diagnose(sink, {}, 0, 0, semantics::level::error, reason); }
}

void lookup(session& sink, std::string_view bytes, std::string_view name) {
    snapshot loaded{sink, bytes};
    auto* ast = loaded.get();
    if (!ast)
        return error(sink, "cannot load the clang snapshot for name lookup");
    for (auto* candidate : candidates(*ast, name)) {
        auto* decl = candidate->getUnderlyingDecl();
        const auto* function = llvm::dyn_cast<FunctionDecl>(decl);
        const auto* tag = llvm::dyn_cast<TagDecl>(decl);
        if (llvm::isa<FunctionTemplateDecl>(decl))
            emit(sink, *decl, "template");
        else if ((function && function->isThisDeclarationADefinition()) || (tag && tag->isThisDeclarationADefinition()))
            emit(sink, *decl, "definition");
        else
            emit(sink, *decl, "declaration");
    }
}

void constrain(session& sink, std::string_view bytes, std::string_view name, std::string_view arguments, deferred& definition) {
    auto loaded = std::make_unique<snapshot>(sink, bytes);
    auto* ast = loaded->get();
    if (!ast)
        return error(sink, "cannot load the clang snapshot for template instantiation");
    FunctionTemplateDecl* selected = nullptr;
    bool overloaded = false;
    for (auto* candidate : candidates(*ast, name)) {
        auto* templated = llvm::dyn_cast<FunctionTemplateDecl>(candidate->getUnderlyingDecl());
        if (!templated)
            continue;
        if (selected && selected->getCanonicalDecl() != templated->getCanonicalDecl())
            overloaded = true;
        selected = templated;
    }
    if (ast->getDiagnostics().hasErrorOccurred())
        return;
    if (!selected)
        return error(sink, "no matching function template");
    if (overloaded)
        return error(sink, "overloaded template needs call arguments");
    if (!selected->getDeclContext()->isFileContext())
        return error(sink, "function template instantiation requires a namespace-scope declaration");
    auto& ctx = ast->getASTContext();
    auto& sema = ast->getSema();
    const auto at = point(*ast, selected->getLocation());
    llvm::SmallVector<llvm::StringRef> parts;
    const llvm::StringRef text{arguments};
    if (!text.trim().empty())
        text.split(parts, ',');
    TemplateArgumentListInfo input(at, at);
    for (const auto part : parts) {
        const auto type = builtin(ctx, part);
        if (type.isNull())
            return error(sink, "expected builtin type arguments for function template instantiation");
        input.addArgument(TemplateArgumentLoc{TemplateArgument{type}, ctx.getTrivialTypeSourceInfo(type, at)});
    }
    Sema::CheckTemplateArgumentInfo checked;
    if (sema.CheckTemplateArgumentList(selected, at, input, {}, false, checked)) {
        if (!ast->getDiagnostics().hasErrorOccurred())
            error(sink, "function template arguments are invalid or their constraints are unsatisfied");
        return;
    }
    void* position = nullptr;
    auto* function = selected->findSpecialization(checked.CanonicalConverted, position);
    if (!function)
        function = sema.InstantiateFunctionDeclaration(selected, TemplateArgumentList::CreateCopy(ctx, checked.SugaredConverted), at);
    if (!function || function->isInvalidDecl()) {
        if (!ast->getDiagnostics().hasErrorOccurred())
            error(sink, "clang could not instantiate the function template declaration");
        return;
    }
    ConstraintSatisfaction constraints;
    if (sema.CheckFunctionConstraints(function, constraints, at) || !constraints.IsSatisfied) {
        if (!ast->getDiagnostics().hasErrorOccurred())
            error(sink, "function template constraints are unsatisfied");
        return;
    }
    emit(sink, *function, "specialization");
    definition = std::make_shared<instantiation>(std::move(loaded), at, function, sink);
}

void instantiate(deferred pending) {
    auto* ast = pending->loaded->get();
    auto& function = *pending->function;
    ast->getSema().InstantiateFunctionDefinition(pending->at, &function, true, true, true);
    if (ast->getDiagnostics().hasErrorOccurred() || function.isInvalidDecl())
        return;
    if (!function.hasBody())
        return error(pending->sink, "clang could not instantiate the function template definition");
    emit(pending->sink, function, "instantiation");
}
}
