module;
#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/EquivalenceClasses.h>
#include <llvm/IR/GlobalAlias.h>
#include <llvm/IR/GlobalIFunc.h>
#include <llvm/IR/Verifier.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DebugInfo.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/InlineAsm.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/Object/ArchiveWriter.h>
#include <llvm/Support/MemoryBufferRef.h>
#include <llvm/Transforms/Utils/Cloning.h>

module compiler:partition;
import std;
import :bridge;

namespace compiler {
struct encoding_session {
    std::shared_ptr<llvm::LLVMContext> context;
    std::vector<std::unique_ptr<llvm::Module>> units;
    std::mutex mutex;
};

struct encoder {
    std::shared_ptr<encoding_session> owner;
    const llvm::Module& module;
};

auto serialize(const encoder& unit) -> std::string {
    std::lock_guard held(unit.owner->mutex);
    llvm::SmallVector<char> bytes;
    llvm::raw_svector_ostream output(bytes);
    llvm::WriteBitcodeToFile(unit.module, output);
    return std::string(bytes.data(), bytes.size());
}

void partition(llvm::Module& module, fragments& result, const std::shared_ptr<llvm::LLVMContext>& context);
namespace {
using namespace llvm;

void strip_debug_flags(Module& module) {
    auto* flags = module.getModuleFlagsMetadata();
    if (!flags)
        return;
    SmallVector<MDNode*, 8> kept;
    bool changed = false;
    for (unsigned i = 0; i < flags->getNumOperands(); ++i) {
        auto* entry = flags->getOperand(i);
        if (entry && entry->getNumOperands() >= 2)
            if (const auto* key = dyn_cast_or_null<MDString>(entry->getOperand(1))) {
                const auto name = key->getString();
                if (name == "Dwarf Version" || name == "Debug Info Version" || name == "CodeView") {
                    changed = true;
                    continue;
                }
            }
        kept.push_back(entry);
    }
    if (!changed)
        return;
    flags->clearOperands();
    for (auto* entry : kept)
        flags->addOperand(entry);
}

auto separable_module(const Module& module) -> bool {
    if (!module.getTargetTriple().isOSBinFormatELF() || !module.getTargetTriple().isX86_64() || !module.getModuleInlineAsm().empty())
        return false;
    for (const auto& metadata : module.named_metadata())
        if (metadata.getName() != "llvm.module.flags" && metadata.getName() != "llvm.ident" && metadata.getName() != "llvm.errno.tbaa")
            return false;
    SmallVector<Module::ModuleFlagEntry, 8> flags;
    module.getModuleFlagsMetadata(flags);
    static constexpr std::array<StringLiteral, 9> allowed{
        "wchar_size", "PIC Level", "PIE Level", "uwtable", "frame-pointer", "RtLibUseGOT", "Code Model", "Large Data Threshold", "target-abi"};
    for (const auto& flag : flags)
        if (!std::ranges::contains(allowed, flag.Key->getString()))
            return false;
    for (const auto& function : module)
        for (const auto& block : function)
            for (const auto& instruction : block)
                if (const auto* call = dyn_cast<CallBase>(&instruction); call && call->isInlineAsm())
                    return false;
    return true;
}

auto needs_definition(const Function& function) -> bool {
    if (function.isUsedByMetadata())
        return true;
    for (const auto& block : function)
        if (block.hasAddressTaken())
            return true;
    SmallVector<const Value*, 8> pending{&function};
    SmallPtrSet<const Value*, 16> visited;
    while (!pending.empty()) {
        const auto* value = pending.pop_back_val();
        for (const auto* user : value->users()) {
            if (isa<GlobalValue>(user) || isa<BlockAddress>(user))
                return true;
            if (isa<Constant>(user) && visited.insert(user).second)
                pending.push_back(user);
        }
    }
    return false;
}

auto separable(const Function& function) -> bool {
    if (function.isDeclaration() || !function.hasName() || function.hasSection() || !function.getPartition().empty() ||
        function.hasMetadataOtherThanDebugLocAndGuid() || function.getSubprogram() || function.hasPrefixData() || function.hasPrologueData() ||
        function.hasFnAttribute(Attribute::Naked) || function.hasDLLExportStorageClass() || function.hasGC())
        return false;
    if (const auto* group = function.getComdat()) {
        if (group->getSelectionKind() != Comdat::Any || !(function.hasLinkOnceODRLinkage() || function.hasWeakODRLinkage()))
            return false;
    } else if (!function.hasExternalLinkage())
        return false;
    return !needs_definition(function);
}

auto cloneable_constant(const GlobalVariable& variable) -> bool {
    return variable.hasLocalLinkage() && variable.isConstant() && variable.hasGlobalUnnamedAddr() && variable.hasInitializer() && !variable.isThreadLocal() &&
           !variable.hasSection() && !variable.hasComdat() && !variable.hasMetadata();
}

class references {
public:
    auto symbols() const -> ArrayRef<const GlobalValue*> { return symbols_; }
    auto constants() const -> ArrayRef<const GlobalVariable*> { return constants_; }

    auto independent(const NamedMDNode& metadata) -> bool {
        return std::ranges::all_of(metadata.operands(), [&](const auto* operand) { return visit(operand); }) && symbols_.empty() && constants_.empty();
    }

    auto collect(const Function& function) -> bool {
        if (function.hasPersonalityFn() && !visit(*function.getPersonalityFn()))
            return false;
        SmallVector<std::pair<unsigned, MDNode*>, 4> metadata;
        function.getAllMetadata(metadata);
        for (const auto& [kind, node] : metadata)
            if (!visit(node))
                return false;
        for (const auto& block : function)
            for (const auto& instruction : block) {
                for (const auto& operand : instruction.operands())
                    if (!visit(*operand.get()))
                        return false;
                metadata.clear();
                instruction.getAllMetadata(metadata);
                for (const auto& [kind, node] : metadata)
                    if (!visit(node))
                        return false;
            }
        return true;
    }

private:
    auto visit(const Value& value) -> bool {
        if (!values_.insert(&value).second)
            return true;
        if (const auto* global = dyn_cast<GlobalValue>(&value)) {
            if (const auto* variable = dyn_cast<GlobalVariable>(global); variable && cloneable_constant(*variable)) {
                constants_.push_back(variable);
                return visit(*variable->getInitializer());
            }
            if (global->hasLocalLinkage() || global->hasAppendingLinkage() || !global->hasName() || !(isa<Function, GlobalVariable>(global)))
                return false;
            const auto name = global->getName();
            if (name.starts_with("llvm.local") || name.starts_with("llvm.eh.recoverfp") || name.starts_with("llvm.coro.") || name.starts_with("llvm.type.") ||
                name.starts_with("llvm.icall.branch.funnel"))
                return false;
            symbols_.push_back(global);
            return true;
        }
        if (isa<BlockAddress, InlineAsm>(&value))
            return false;
        if (const auto* metadata = dyn_cast<MetadataAsValue>(&value))
            return visit(metadata->getMetadata());
        if (const auto* constant = dyn_cast<Constant>(&value))
            for (const auto& operand : constant->operands())
                if (!visit(*operand.get()))
                    return false;
        return true;
    }

    auto visit(const Metadata* metadata) -> bool {
        if (!metadata || !metadata_.insert(metadata).second)
            return true;
        if (isa<LocalAsMetadata>(metadata))
            return false;
        if (const auto* value = dyn_cast<ConstantAsMetadata>(metadata))
            return visit(*value->getValue());
        if (const auto* node = dyn_cast<MDNode>(metadata))
            for (const auto& operand : node->operands())
                if (!visit(operand.get()))
                    return false;
        return true;
    }

    SmallPtrSet<const Value*, 32> values_;
    SmallPtrSet<const Metadata*, 16> metadata_;
    SmallVector<const GlobalValue*, 8> symbols_;
    SmallVector<const GlobalVariable*, 8> constants_;
};

void declare(Function& function) {
    function.setComdat(nullptr);
    function.setSection("");
    function.clearMetadata();
    function.setPersonalityFn(nullptr);
    function.setPrefixData(nullptr);
    function.setPrologueData(nullptr);
}

void declare(const GlobalValue& source, Module& module, ValueToValueMapTy& mapped) {
    const auto linkage = source.hasExternalWeakLinkage() ? GlobalValue::ExternalWeakLinkage : GlobalValue::ExternalLinkage;
    if (const auto* function = dyn_cast<Function>(&source)) {
        auto* copy = Function::Create(function->getFunctionType(), linkage, function->getAddressSpace(), function->getName(), &module);
        copy->copyAttributesFrom(function);
        declare(*copy);
        mapped[function] = copy;
    } else {
        const auto& variable = cast<GlobalVariable>(source);
        auto* copy = new GlobalVariable(module, variable.getValueType(), variable.isConstant(), linkage, nullptr, variable.getName(), nullptr,
                                        variable.getThreadLocalMode(), variable.getAddressSpace(), variable.isExternallyInitialized());
        copy->copyAttributesFrom(&variable);
        copy->setComdat(nullptr);
        copy->setSection("");
        mapped[&variable] = copy;
    }
}

void defined(const Module& module, fragments& result) {
    for (const auto& value : module.global_values())
        if (!value.isDeclaration() && value.hasName() && !value.hasLocalLinkage() && !value.hasAppendingLinkage())
            compiler::defines(result, value.getName());
}

void emit(std::unique_ptr<Module> unit, StringRef linkage, fragments& result, const std::shared_ptr<encoding_session>& owner) {
    auto& module = *owner->units.emplace_back(std::move(unit));
    module.setModuleIdentifier("");
    module.setSourceFileName("");
    if (auto* ident = module.getNamedMetadata("llvm.ident"))
        module.eraseNamedMetadata(ident);
    std::string ir;
    raw_string_ostream stream(ir);
    module.print(stream, nullptr);
    compiler::fragment(result, linkage, ir, std::make_shared<const encoder>(owner, module));
    defined(module, result);
}

void emit_components(Module& module, fragments& result, const std::shared_ptr<encoding_session>& storage) {
    using symbol = const GlobalValue*;
    EquivalenceClasses<symbol> components;
    DenseMap<const Comdat*, symbol> owners;
    SmallVector<symbol> definitions;
    for (auto& value : module.global_values()) {
        if (value.isDeclaration())
            continue;
        definitions.push_back(&value);
        components.insert(&value);
        if (auto* comdat = value.getComdat()) {
            auto [owner, first] = owners.try_emplace(comdat, &value);
            if (!first)
                components.unionSets(&value, owner->second);
        }
        if (auto* alias = dyn_cast<GlobalAlias>(&value)) {
            auto* target = alias->getAliaseeObject();
            if (!target)
                return compiler::reject(result, "LLVM alias has no identifiable target");
            components.unionSets(&value, target);
        }
        if (auto* indirect = dyn_cast<GlobalIFunc>(&value)) {
            auto* target = indirect->getResolverFunction();
            if (!target)
                return compiler::reject(result, "LLVM indirect function has no resolver");
            components.unionSets(&value, target);
        }
        const auto* function = dyn_cast<Function>(&value);
        if (value.hasName() && !value.hasLocalLinkage() && !value.isDiscardableIfUnused() && !(function && needs_definition(*function)))
            continue;
        SmallVector<const Value*> pending{&value};
        SmallPtrSet<const Value*, 16> visited;
        while (!pending.empty()) {
            const auto* current = pending.pop_back_val();
            for (const auto* user : current->users()) {
                if (!visited.insert(user).second)
                    continue;
                if (const auto* owner = dyn_cast<GlobalValue>(user))
                    components.unionSets(&value, owner);
                else if (const auto* instruction = dyn_cast<Instruction>(user))
                    components.unionSets(&value, instruction->getFunction());
                else if (isa<Constant>(user))
                    pending.push_back(user);
            }
        }
    }
    SmallPtrSet<symbol, 16> emitted;
    for (auto* definition : definitions) {
        auto* leader = components.getLeaderValue(definition);
        if (!emitted.insert(leader).second)
            continue;
        ValueToValueMapTy mapped;
        auto slice = CloneModule(module, mapped, [&](symbol value) { return !value->isDeclaration() && components.getLeaderValue(value) == leader; });
        SmallVector<GlobalValue*> unused;
        for (auto& value : slice->global_values()) {
            if (!value.isDeclaration())
                continue;
            value.removeDeadConstantUsers();
            if (value.use_empty() && !value.isUsedByMetadata())
                unused.push_back(&value);
        }
        for (auto* value : unused)
            value->eraseFromParent();
        std::string error;
        raw_string_ostream diagnostic(error);
        if (verifyModule(*slice, &diagnostic))
            return compiler::reject(result, error);
        emit(std::move(slice), {}, result, storage);
    }
}

struct group {
    StringRef name;
    SmallVector<Function*, 1> members{};
    bool extractable = true;
};

auto extract(Module& module, const group& group, fragments& result, const std::shared_ptr<encoding_session>& storage) -> bool {
    if (!group.extractable)
        return false;
    references needed;
    for (const auto* function : group.members)
        if (!needed.collect(*function))
            return false;
    auto unit = std::make_unique<Module>("", module.getContext());
    auto& slice = *unit;
    slice.setTargetTriple(module.getTargetTriple());
    slice.setDataLayout(module.getDataLayout());
    if (auto* flags = module.getModuleFlagsMetadata())
        for (auto* flag : flags->operands())
            slice.addModuleFlag(flag);
    if (auto* alias = module.getNamedMetadata("llvm.errno.tbaa")) {
        auto* copy = slice.getOrInsertNamedMetadata(alias->getName());
        for (auto* operand : alias->operands())
            copy->addOperand(operand);
    }
    ValueToValueMapTy mapped;
    for (const auto* function : group.members) {
        auto* copy = Function::Create(function->getFunctionType(), function->getLinkage(), function->getAddressSpace(), function->getName(), &slice);
        mapped[function] = copy;
    }
    for (const auto* reference : needed.symbols())
        if (!mapped.count(reference))
            declare(*reference, slice, mapped);
    std::size_t constant_index = 0;
    for (const auto* variable : needed.constants()) {
        auto* copy = new GlobalVariable(slice, variable->getValueType(), true, GlobalValue::PrivateLinkage, nullptr, ".c" + std::to_string(constant_index++),
                                        nullptr, GlobalValue::NotThreadLocal, variable->getAddressSpace(), false);
        copy->copyAttributesFrom(variable);
        copy->setLinkage(GlobalValue::PrivateLinkage);
        copy->setUnnamedAddr(GlobalValue::UnnamedAddr::Global);
        copy->setComdat(nullptr);
        copy->setSection("");
        mapped[variable] = copy;
    }
    for (const auto* variable : needed.constants())
        cast<GlobalVariable>(mapped[variable])->setInitializer(MapValue(variable->getInitializer(), mapped, RF_None));
    for (const auto* function : group.members) {
        auto* copy = cast<Function>(mapped[function]);
        for (const auto& argument : function->args())
            mapped[&argument] = copy->getArg(argument.getArgNo());
        SmallVector<ReturnInst*, 4> returns;
        CloneFunctionInto(copy, function, mapped, CloneFunctionChangeType::ClonedModule, returns);
        if (const auto* comdat = function->getComdat()) {
            auto* target = slice.getOrInsertComdat(comdat->getName());
            target->setSelectionKind(comdat->getSelectionKind());
            copy->setComdat(target);
        }
    }
    emit(std::move(unit), group.name, result, storage);
    for (auto* function : group.members) {
        function->deleteBody();
        declare(*function);
    }
    return true;
}
}

void archive(std::string_view path, std::span<const std::string_view> objects, emission& result) {
    std::vector<std::string> names;
    std::vector<llvm::NewArchiveMember> members;
    names.reserve(objects.size());
    members.reserve(objects.size());
    for (const auto object : objects) {
        const auto& name = names.emplace_back(std::to_string(names.size()) + ".o");
        members.emplace_back(llvm::MemoryBufferRef(object, name));
    }
    if (auto error = llvm::writeArchive(path, members, llvm::SymtabWritingMode::NoSymtab, llvm::object::Archive::K_GNU, true, false)) {
        const auto message = llvm::toString(std::move(error));
        compiler::write(result, product::error, message);
    }
}

void partition(std::string_view bitcode, fragments& result) {
    auto context = std::make_shared<llvm::LLVMContext>();
    auto parsed = llvm::parseBitcodeFile(llvm::MemoryBufferRef(bitcode, "unit"), *context);
    if (!parsed)
        return compiler::reject(result, llvm::toString(parsed.takeError()));
    partition(**parsed, result, context);
}

void partition(llvm::Module& module, fragments& result, const std::shared_ptr<llvm::LLVMContext>& context) {
    auto storage = std::make_shared<encoding_session>();
    storage->context = context;
    llvm::StripDebugInfo(module);
    strip_debug_flags(module);
    const auto* alias = module.getNamedMetadata("llvm.errno.tbaa");
    if (!module.getModuleInlineAsm().empty())
        return compiler::reject(result, "module-level assembly has no LLVM symbol dependency graph");
    if (!separable_module(module) || (alias && !references{}.independent(*alias)))
        return emit_components(module, result, storage);
    llvm::DenseMap<const llvm::Comdat*, std::size_t> comdats;
    llvm::SmallVector<group> groups;
    for (auto& function : module) {
        if (const auto* comdat = function.getComdat()) {
            const auto [at, added] = comdats.try_emplace(comdat, groups.size());
            if (added)
                groups.push_back({.name = comdat->getName()});
            auto& group = groups[at->second];
            group.members.push_back(&function);
            group.extractable &= separable(function);
        } else if (separable(function))
            groups.push_back({.name = function.getName(), .members = {&function}});
    }
    for (const auto& symbol : module.global_values())
        if (!llvm::isa<llvm::Function>(symbol))
            if (const auto* comdat = symbol.getComdat())
                if (const auto found = comdats.find(comdat); found != comdats.end())
                    groups[found->second].extractable = false;
    bool extracted = false;
    for (const auto& group : groups)
        extracted |= extract(module, group, result, storage);
    if (extracted) {
        bool removed = true;
        while (removed) {
            removed = false;
            llvm::SmallVector<llvm::GlobalVariable*, 8> dead;
            for (auto& global : module.globals()) {
                if (!cloneable_constant(global))
                    continue;
                global.removeDeadConstantUsers();
                if (global.use_empty() && !global.isUsedByMetadata())
                    dead.push_back(&global);
            }
            for (auto* global : dead) {
                global->eraseFromParent();
                removed = true;
            }
        }
    }
    emit_components(module, result, storage);
}
}
