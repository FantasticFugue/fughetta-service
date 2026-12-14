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
#include <clang/Sema/Lookup.h>
#include <clang/Sema/Sema.h>
#include <clang/Serialization/PCHContainerOperations.h>
#include <clang/UnifiedSymbolResolution/USRGeneration.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/VirtualFileSystem.h>

import std;
import spdlog;
import number;
import async;
import coroutine;
import native;
import content;
import storage;
import translation;
import compiler;
import evaluation;

namespace reentry_bench {
using job_type = decltype(compiler::start(std::declval<const workspaces::world&>(), translation::unit{}));
using clock = std::chrono::steady_clock;
using kind_type = decltype(std::declval<job_type&>().fetch(std::string{}));

constexpr llvm::StringLiteral snapshot_path("/__modules__/query.ast");
constexpr llvm::StringLiteral root("/__fughetta__/");

auto resident() -> std::size_t {
    std::ifstream status{"/proc/self/status"};
    for (std::string line; std::getline(status, line);)
        if (line.starts_with("VmRSS:")) {
            auto digits = std::string_view{line}.substr(6);
            digits.remove_prefix(std::min(digits.find_first_not_of(" \t"), digits.size()));
            return util::parse_number<std::size_t>(digits.substr(0, digits.find(' '))).value_or(0);
        }
    return 0;
}

class memory_file final : public llvm::vfs::File {
    llvm::vfs::Status status_;
    std::string_view bytes_;

public:
    memory_file(llvm::vfs::Status status, std::string_view bytes) : status_(std::move(status)), bytes_(bytes) {}
    auto status() -> llvm::ErrorOr<llvm::vfs::Status> override { return status_; }
    auto getBuffer(const llvm::Twine& name, std::int64_t, bool, bool) -> llvm::ErrorOr<std::unique_ptr<llvm::MemoryBuffer>> override {
        return llvm::MemoryBuffer::getMemBuffer(llvm::StringRef{bytes_.data(), bytes_.size()}, name.str(), false);
    }
    auto close() -> std::error_code override { return {}; }
};

struct counters {
    std::size_t calls{}, fetched{}, bytes{};
    double fetching{};
};

class direct final : public llvm::vfs::FileSystem {
    struct node {
        kind_type kind;
        std::string_view bytes;
        std::uint64_t id;
    };
    job_type& job_;
    std::string_view image_;
    counters& seen_;
    std::map<std::string, node, std::less<>> cache_;

    auto find(const llvm::Twine& path) -> std::optional<std::pair<llvm::StringRef, node>> {
        ++seen_.calls;
        llvm::SmallString<256> name;
        path.toVector(name);
        if (!llvm::sys::path::is_absolute(name))
            llvm::sys::path::make_absolute(root, name);
        llvm::sys::path::remove_dots(name, true);
        auto [at, inserted] = cache_.try_emplace(std::string{name.str()}, node{kind_type::absent, {}, cache_.size() + 1});
        if (inserted) {
            if (name == snapshot_path) {
                at->second.kind = kind_type::file;
                at->second.bytes = image_;
            } else {
                const auto began = clock::now();
                at->second.kind = job_.fetch(name.str().str());
                if (at->second.kind == kind_type::file)
                    at->second.bytes = job_.buffer;
                seen_.fetching += std::chrono::duration<double, std::milli>{clock::now() - began}.count();
                ++seen_.fetched;
                seen_.bytes += at->second.bytes.size();
            }
        }
        if (at->second.kind == kind_type::absent)
            return std::nullopt;
        return std::pair{llvm::StringRef{at->first}, at->second};
    }
    static auto describe(llvm::StringRef name, const node& item) -> llvm::vfs::Status {
        return {name,
                llvm::sys::fs::UniqueID{1, item.id},
                llvm::sys::TimePoint<>{},
                0,
                0,
                item.bytes.size(),
                item.kind == kind_type::file ? llvm::sys::fs::file_type::regular_file : llvm::sys::fs::file_type::directory_file,
                llvm::sys::fs::all_all};
    }

public:
    direct(job_type& job, std::string_view image, counters& seen) : job_(job), image_(image), seen_(seen) {}
    auto status(const llvm::Twine& path) -> llvm::ErrorOr<llvm::vfs::Status> override {
        if (const auto found = find(path))
            return describe(found->first, found->second);
        return std::make_error_code(std::errc::no_such_file_or_directory);
    }
    auto openFileForRead(const llvm::Twine& path) -> llvm::ErrorOr<std::unique_ptr<llvm::vfs::File>> override {
        const auto found = find(path);
        if (!found)
            return std::make_error_code(std::errc::no_such_file_or_directory);
        if (found->second.kind != kind_type::file)
            return std::make_error_code(std::errc::is_a_directory);
        return std::make_unique<memory_file>(describe(found->first, found->second), found->second.bytes);
    }
    auto dir_begin(const llvm::Twine&, std::error_code& error) -> llvm::vfs::directory_iterator override {
        error = std::make_error_code(std::errc::operation_not_supported);
        return {};
    }
    auto setCurrentWorkingDirectory(const llvm::Twine&) -> std::error_code override { return {}; }
    auto getCurrentWorkingDirectory() const -> llvm::ErrorOr<std::string> override { return root.str(); }
};

struct collected final : clang::DiagnosticConsumer {
    std::vector<std::string> errors;
    void HandleDiagnostic(clang::DiagnosticsEngine::Level level, const clang::Diagnostic& d) override {
        clang::DiagnosticConsumer::HandleDiagnostic(level, d);
        if (level < clang::DiagnosticsEngine::Error)
            return;
        llvm::SmallString<256> text;
        d.FormatDiagnostic(text);
        errors.emplace_back(text.str());
    }
};

struct host {
    clang::PCHContainerOperations containers;
    counters seen;
    collected messages;
    std::unique_ptr<clang::ASTUnit> ast;
};

auto load(host& into, job_type& job, std::string_view image, clang::ASTUnit::WhatToLoad what) -> bool {
    auto input = llvm::makeIntrusiveRefCnt<direct>(job, image, into.seen);
    auto options = std::make_shared<clang::DiagnosticOptions>();
    auto engine = clang::CompilerInstance::createDiagnostics(*input, *options, &into.messages, false);
    into.ast = clang::ASTUnit::LoadFromASTFile(snapshot_path, into.containers.getRawReader(), what, std::move(input), std::move(options), std::move(engine),
                                               clang::FileSystemOptions{}, clang::HeaderSearchOptions{});
    return into.ast != nullptr;
}

auto identifier(clang::ASTUnit& ast, llvm::StringRef part) -> clang::DeclarationName { return clang::DeclarationName{&ast.getASTContext().Idents.get(part)}; }

auto shallow(clang::ASTUnit& ast, llvm::StringRef name) -> std::size_t {
    clang::DeclContext* within = ast.getASTContext().getTranslationUnitDecl();
    name.consume_front("::");
    while (!name.empty()) {
        auto [part, tail] = name.split("::");
        const auto found = within->lookup(identifier(ast, part));
        if (tail.empty())
            return static_cast<std::size_t>(std::distance(found.begin(), found.end()));
        if (found.empty())
            return 0;
        within = llvm::dyn_cast<clang::NamespaceDecl>(found.front());
        if (!within)
            return 0;
        name = tail;
    }
    return 0;
}

auto qualified(clang::ASTUnit& ast, llvm::StringRef name) -> llvm::SmallVector<clang::NamedDecl*> {
    auto& sema = ast.getSema();
    clang::DeclContext* within = ast.getASTContext().getTranslationUnitDecl();
    name.consume_front("::");
    while (!name.empty()) {
        auto [part, tail] = name.split("::");
        clang::LookupResult lookup{sema, identifier(ast, part), {}, clang::Sema::LookupOrdinaryName};
        lookup.suppressDiagnostics();
        sema.LookupQualifiedName(lookup, within);
        if (tail.empty())
            return {lookup.begin(), lookup.end()};
        if (!lookup.isSingleResult())
            return {};
        within = llvm::dyn_cast<clang::NamespaceDecl>(lookup.getFoundDecl());
        if (!within)
            return {};
        name = tail;
    }
    return {};
}

auto location(clang::ASTUnit& ast, clang::SourceLocation fallback) -> clang::SourceLocation {
    if (auto file = ast.getFileManager().getFileRef(ast.getOriginalSourceFileName()))
        if (const auto at = ast.getSourceManager().getLocForEndOfFile(ast.getSourceManager().translateFile(*file)); at.isValid())
            return at;
    return fallback;
}

struct outcome {
    bool instantiated{}, sticky{};
    std::vector<std::string> errors;
    auto operator==(const outcome&) const -> bool = default;
};

auto instantiate(host& loaded, llvm::StringRef name) -> outcome {
    auto& ast = *loaded.ast;
    const auto before = loaded.messages.errors.size();
    outcome result;
    const auto finish = [&] {
        result.sticky = ast.getDiagnostics().hasErrorOccurred();
        result.errors.assign(loaded.messages.errors.begin() + static_cast<std::ptrdiff_t>(before), loaded.messages.errors.end());
        return result;
    };
    const auto found = qualified(ast, name);
    if (found.size() != 1)
        return finish();
    auto* selected = llvm::dyn_cast<clang::FunctionTemplateDecl>(found.front()->getUnderlyingDecl());
    if (!selected)
        return finish();
    auto& ctx = ast.getASTContext();
    auto& sema = ast.getSema();
    const auto at = location(ast, selected->getLocation());
    clang::TemplateArgumentListInfo input(at, at);
    input.addArgument(clang::TemplateArgumentLoc{clang::TemplateArgument{ctx.IntTy}, ctx.getTrivialTypeSourceInfo(ctx.IntTy, at)});
    clang::Sema::CheckTemplateArgumentInfo checked;
    if (sema.CheckTemplateArgumentList(selected, at, input, {}, false, checked))
        return finish();
    void* position = nullptr;
    auto* function = selected->findSpecialization(checked.CanonicalConverted, position);
    if (!function)
        function = sema.InstantiateFunctionDeclaration(selected, clang::TemplateArgumentList::CreateCopy(ctx, checked.SugaredConverted), at);
    if (!function || function->isInvalidDecl())
        return finish();
    clang::ConstraintSatisfaction constraints;
    if (sema.CheckFunctionConstraints(function, constraints, at) || !constraints.IsSatisfied)
        return finish();
    sema.InstantiateFunctionDefinition(at, function, true, true, true);
    result.instantiated = function->hasBody() && !function->isInvalidDecl();
    return finish();
}

auto milliseconds(clock::time_point since) -> double { return std::chrono::duration<double, std::milli>{clock::now() - since}.count(); }

auto median(std::vector<double> samples) -> double {
    std::ranges::sort(samples);
    return samples[samples.size() / 2];
}

auto show(const outcome& item) -> std::string {
    std::string text = std::format("instantiated={} sticky={} errors={}", item.instantiated, item.sticky, item.errors.size());
    for (const auto& error : item.errors)
        text += "\n      " + error;
    return text;
}
}

auto main(int argc, char** argv) -> int {
    using namespace reentry_bench;
    const auto arguments = std::span{argv, static_cast<std::size_t>(argc)};
    const auto rounds = arguments.size() > 1 ? util::parse_number<std::int32_t>(arguments[1]).value() : std::int32_t{9};
    const auto temp = std::filesystem::current_path() / std::format("fughetta-reentry-{}", std::random_device{}());
    const auto origin = temp / "origin", state = temp / "views";
    std::filesystem::create_directories(origin);
    std::ofstream{origin / "queries.cpp"} << "#include <vector>\n#include <string>\n#include <map>\n#include <algorithm>\n#include <memory>\n"
                                             "namespace api {\n"
                                             "template<class T> T plus_one(T value) { return value + 1; }\n"
                                             "template<class T> requires (sizeof(T) > sizeof(int)) T larger(T value) { return value; }\n"
                                             "template<class T> T broken(T value) { return value.missing(); }\n"
                                             "template<class T> T wrapper(T value) { return broken(value); }\n"
                                             "template<class T> std::vector<T> listed(T value) { return std::vector<T>(3, value); }\n"
                                             "}\n"
                                             "int main() { return api::plus_one(1) + static_cast<int>(std::string{\"a\"}.size()); }\n";

    native::context context;
    auto io = context.get_scheduler();
    execution::thread_pool workers{2};
    evaluation::evaluator graph{workers, temp, storage::options{.path = (temp / "records.sqlite").string(), .dsn = "", .pool_size = 2}, 256u << 20};
    const auto space = std::make_shared<workspaces::workspace>(origin, state / "one", temp, storage::options{.path = {}, .dsn = "", .pool_size = 2});
    const workspaces::world world{space, workers};

    const translation::unit request{.path = "queries.cpp", .snapshot = true, .index_symbols = false};
    auto began = clock::now();
    const auto checked = cores::run(context, graph.demand<translation::compile>(io, world, request)).value();
    const auto compile = milliseconds(began);
    if (!checked->value || checked->value->failed) {
        for (const auto& issue : checked->diagnostics)
            console::print(std::format("{}:{}: {}", issue.path, issue.line, issue.message));
        return 1;
    }
    const auto image = cores::run(context, graph.store().get(io, checked->value->snapshot)).value();
    const std::string_view bytes = *image;
    const auto options = checked->value->options;
    console::print(std::format("snapshot: {} KiB, compile with snapshot {:.1f} ms, check inputs {}", bytes.size() / 1024, compile,
                               (checked.dependencies ? checked.dependencies->facts.size() : 0)));

    const auto production = [&](std::string name, std::string identity) {
        std::vector<double> samples;
        std::size_t reads = 0, symbols = 0, diagnostics = 0;
        for (int i = 0; i < rounds; ++i) {
            auto job = compiler::start(world, translation::unit{.path = "queries.cpp", .command = options});
            const auto start = clock::now();
            if (identity.empty())
                job.lookup(bytes, name);
            else {
                job.constrain(bytes, name, "int");
                if (job.definition)
                    job.instantiate();
            }
            samples.push_back(milliseconds(start));
            reads = job.reads.size();
            symbols = job.facts.symbols.size();
            diagnostics = job.result.diagnostics.size();
        }
        return std::tuple{median(samples), reads, symbols, diagnostics};
    };
    const auto [view_lookup, view_reads, view_found, view_issues] = production("::api::plus_one", "");
    console::print(std::format("A view + overlay + LoadEverything, lookup: {:.2f} ms, reads {}, found {}, diagnostics {}", view_lookup, view_reads, view_found,
                               view_issues));

    std::string identity;
    {
        host probe;
        auto job = compiler::start(world, translation::unit{.path = "queries.cpp", .command = options});
        load(probe, job, bytes, clang::ASTUnit::LoadEverything);
        const auto found = qualified(*probe.ast, "::api::plus_one");
        llvm::SmallString<128> usr;
        clang::index::generateUSRForDecl(found.front(), usr);
        identity = usr.str();
    }
    const auto [view_instance, instance_reads, instance_found, instance_issues] = production("::api::plus_one", identity);
    console::print(std::format("A view + overlay + LoadEverything, instantiate plus_one<int>: {:.2f} ms, reads {}, found {}, diagnostics {}", view_instance,
                               instance_reads, instance_found, instance_issues));

    const auto fresh = [&](clang::ASTUnit::WhatToLoad what, auto&& query) {
        std::vector<double> loads, queries;
        counters seen;
        std::size_t reads = 0;
        for (int i = 0; i < rounds; ++i) {
            host loaded;
            auto job = compiler::start(world, translation::unit{.path = "queries.cpp", .command = options});
            const auto start = clock::now();
            if (!load(loaded, job, bytes, what))
                throw std::runtime_error("expected the snapshot to load");
            loads.push_back(milliseconds(start));
            const auto asked = clock::now();
            query(loaded);
            queries.push_back(milliseconds(asked));
            seen = loaded.seen;
            reads = job.reads.size();
        }
        console::print(std::format("   load {:.2f} ms, query {:.3f} ms, vfs calls {}, fetched {} ({} KiB, {:.2f} ms in fetch), reads {}", median(loads),
                                   median(queries), seen.calls, seen.fetched, seen.bytes / 1024, seen.fetching, reads));
    };
    console::print("B direct vfs + LoadEverything, Sema lookup:");
    fresh(clang::ASTUnit::LoadEverything, [](host& loaded) { return qualified(*loaded.ast, "::api::plus_one").size(); });
    console::print("B direct vfs + LoadEverything, instantiate plus_one<int>:");
    fresh(clang::ASTUnit::LoadEverything, [](host& loaded) { return instantiate(loaded, "::api::plus_one"); });
    console::print("B direct vfs + LoadEverything, instantiate listed<int> (pulls std::vector):");
    fresh(clang::ASTUnit::LoadEverything, [](host& loaded) { return instantiate(loaded, "::api::listed"); });
    console::print("D direct vfs + LoadASTOnly, DeclContext lookup:");
    fresh(clang::ASTUnit::LoadASTOnly, [](host& loaded) { return shallow(*loaded.ast, "::api::plus_one"); });

    {
        const auto before = resident();
        host warm;
        auto job = compiler::start(world, translation::unit{.path = "queries.cpp", .command = options});
        began = clock::now();
        load(warm, job, bytes, clang::ASTUnit::LoadEverything);
        const auto loading = milliseconds(began);
        const auto loaded_rss = resident();
        std::vector<double> lookups, instances, heavy;
        for (int i = 0; i < rounds; ++i) {
            auto start = clock::now();
            qualified(*warm.ast, "::api::plus_one");
            lookups.push_back(milliseconds(start));
        }
        auto start = clock::now();
        const auto first = instantiate(warm, "::api::plus_one");
        const auto first_instance = milliseconds(start);
        for (int i = 0; i < rounds; ++i) {
            start = clock::now();
            instantiate(warm, "::api::plus_one");
            instances.push_back(milliseconds(start));
        }
        start = clock::now();
        const auto listed = instantiate(warm, "::api::listed");
        const auto listed_first = milliseconds(start);
        console::print(
            std::format("C hot host: load {:.2f} ms once, rss +{} KiB; lookup {:.3f} ms; instantiate plus_one first {:.3f} ms, repeat {:.3f} ms ({})", loading,
                        loaded_rss - before, median(lookups), first_instance, median(instances), first.instantiated));
        console::print(std::format("C hot host: instantiate listed<int> (pulls std::vector) first {:.2f} ms ({}), rss now +{} KiB, fetched {}", listed_first,
                                   listed.instantiated, resident() - before, warm.seen.fetched));
    }

    console::print("consistency: fresh host per query");
    std::map<std::string, outcome> alone;
    for (const auto name : {"::api::broken", "::api::wrapper", "::api::plus_one", "::api::larger"}) {
        host loaded;
        auto job = compiler::start(world, translation::unit{.path = "queries.cpp", .command = options});
        load(loaded, job, bytes, clang::ASTUnit::LoadEverything);
        alone[name] = instantiate(loaded, name);
        console::print(std::format("  {}: {}", name, show(alone[name])));
    }
    std::int32_t mismatches = 0;
    for (const auto& order : {std::array{"::api::broken", "::api::wrapper", "::api::plus_one", "::api::larger"},
                              std::array{"::api::wrapper", "::api::broken", "::api::larger", "::api::plus_one"},
                              std::array{"::api::larger", "::api::plus_one", "::api::wrapper", "::api::broken"}}) {
        host shared;
        auto job = compiler::start(world, translation::unit{.path = "queries.cpp", .command = options});
        load(shared, job, bytes, clang::ASTUnit::LoadEverything);
        console::print(std::format("consistency: one hot host, order {} {} {} {}", order[0], order[1], order[2], order[3]));
        for (const auto name : order) {
            const auto got = instantiate(shared, name);
            const bool same = got.instantiated == alone[name].instantiated && got.errors == alone[name].errors;
            mismatches += same ? 0 : 1;
            console::print(std::format("  {}: {}{}", name, show(got), same ? "" : "   <-- differs from fresh"));
        }
    }
    console::print(std::format("hot host order mismatches: {}", mismatches));
    std::filesystem::remove_all(temp);
}
