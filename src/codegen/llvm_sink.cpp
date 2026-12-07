#include "codegen/llvm_sink.hpp"

#include "crux.hpp"

#include <algorithm>
#include <bit>
#include <cctype>
#include <charconv>
#include <cstring>
#include <sstream>
#include <stdexcept>

namespace crux {
using lowering::AtomicOrder;
using lowering::AtomicRmw;
using lowering::IrType;
using lowering::IrTypeNode;
using lowering::Ref;

namespace {
[[noreturn]] void internal(const std::string& message) {
    throw std::logic_error("internal error: LlvmSink: " + message);
}
// `%name` / `@name` / `%"name"` -> `name`.
std::string unsigiled(const std::string& spelled) {
    std::string out = spelled.empty() ? spelled : spelled.substr(1);
    if (out.size() >= 2 && out.front() == '"' && out.back() == '"') {
        out = out.substr(1, out.size() - 2);
    }
    return out;
}
LLVMIntPredicate predicate(lowering::Pred pred) {
    switch (pred) {
    case lowering::Pred::Eq:
        return LLVMIntEQ;
    case lowering::Pred::Ne:
        return LLVMIntNE;
    case lowering::Pred::Slt:
        return LLVMIntSLT;
    case lowering::Pred::Sle:
        return LLVMIntSLE;
    case lowering::Pred::Sgt:
        return LLVMIntSGT;
    case lowering::Pred::Sge:
        return LLVMIntSGE;
    case lowering::Pred::Ult:
        return LLVMIntULT;
    case lowering::Pred::Ule:
        return LLVMIntULE;
    case lowering::Pred::Ugt:
        return LLVMIntUGT;
    case lowering::Pred::Uge:
        return LLVMIntUGE;
    }
    internal("unknown icmp predicate");
}
LLVMRealPredicate predicate(lowering::FPred pred) {
    switch (pred) {
    case lowering::FPred::Oeq:
        return LLVMRealOEQ;
    case lowering::FPred::Une:
        return LLVMRealUNE;
    case lowering::FPred::Olt:
        return LLVMRealOLT;
    case lowering::FPred::Ole:
        return LLVMRealOLE;
    case lowering::FPred::Ogt:
        return LLVMRealOGT;
    case lowering::FPred::Oge:
        return LLVMRealOGE;
    case lowering::FPred::Uno:
        return LLVMRealUNO;
    }
    internal("unknown fcmp predicate");
}
LLVMOpcode opcode(lowering::BinOp op) {
    switch (op) {
    case lowering::BinOp::Add:
        return LLVMAdd;
    case lowering::BinOp::Sub:
        return LLVMSub;
    case lowering::BinOp::Mul:
        return LLVMMul;
    case lowering::BinOp::SDiv:
        return LLVMSDiv;
    case lowering::BinOp::UDiv:
        return LLVMUDiv;
    case lowering::BinOp::SRem:
        return LLVMSRem;
    case lowering::BinOp::URem:
        return LLVMURem;
    case lowering::BinOp::Shl:
        return LLVMShl;
    case lowering::BinOp::AShr:
        return LLVMAShr;
    case lowering::BinOp::LShr:
        return LLVMLShr;
    case lowering::BinOp::And:
        return LLVMAnd;
    case lowering::BinOp::Or:
        return LLVMOr;
    case lowering::BinOp::Xor:
        return LLVMXor;
    case lowering::BinOp::FAdd:
        return LLVMFAdd;
    case lowering::BinOp::FSub:
        return LLVMFSub;
    case lowering::BinOp::FMul:
        return LLVMFMul;
    case lowering::BinOp::FDiv:
        return LLVMFDiv;
    case lowering::BinOp::ExactSDiv:
        return LLVMSDiv;
    }
    internal("unknown binary operator");
}
LLVMOpcode opcode(lowering::CastOp op) {
    switch (op) {
    case lowering::CastOp::Sext:
        return LLVMSExt;
    case lowering::CastOp::Zext:
        return LLVMZExt;
    case lowering::CastOp::Trunc:
        return LLVMTrunc;
    case lowering::CastOp::SIToFP:
        return LLVMSIToFP;
    case lowering::CastOp::UIToFP:
        return LLVMUIToFP;
    case lowering::CastOp::FPToSI:
        return LLVMFPToSI;
    case lowering::CastOp::FPToUI:
        return LLVMFPToUI;
    case lowering::CastOp::FPTrunc:
        return LLVMFPTrunc;
    case lowering::CastOp::FPExt:
        return LLVMFPExt;
    case lowering::CastOp::PtrToInt:
        return LLVMPtrToInt;
    case lowering::CastOp::PtrToAddr:
        return LLVMPtrToAddr;
    case lowering::CastOp::IntToPtr:
        return LLVMIntToPtr;
    case lowering::CastOp::Bitcast:
        return LLVMBitCast;
    }
    internal("unknown cast");
}
} // namespace

LlvmSink::LlvmSink(const LlvmApi& llvm, LLVMContextRef llvm_context, const std::string& name,
                   const TargetDescription& target, bool keep_value_names)
    : api(llvm), context(llvm_context), keep_names(keep_value_names) {
    codeview = std::string_view(target.os) == "windows";
    comdats = triple_has_comdats(target.llvm_triple);
    if (!keep_names) {
        api.LLVMContextSetDiscardValueNames(context, 1);
    }
    module = api.LLVMModuleCreateWithNameInContext(name.c_str(), context);
    // Before the first instruction: alloca / load / store alignments come from it (W4).
    api.LLVMSetDataLayout(module, target.llvm_datalayout);
    api.LLVMSetTarget(module, target.llvm_triple);
    builder = api.LLVMCreateBuilderInContext(context);
    frame_builder = api.LLVMCreateBuilderInContext(context);
    // The runtime preamble TextSink::finish prints: declared whether or not the module calls it.
    auto* ptr = api.LLVMPointerTypeInContext(context, 0);
    auto* i32 = api.LLVMIntTypeInContext(context, 32);
    auto* i64 = api.LLVMIntTypeInContext(context, 64);
    auto* none = api.LLVMVoidTypeInContext(context);
    const auto declare_runtime = [&](const char* function_name, LLVMTypeRef result,
                                     std::vector<LLVMTypeRef> params) {
        return api.LLVMAddFunction(
            module, function_name,
            api.LLVMFunctionType(result, params.data(), static_cast<unsigned>(params.size()), 0));
    };
    auto* panic = declare_runtime("crux_panic", none, {ptr, ptr, i32, i32});
    add_attributes(panic, nullptr, static_cast<unsigned>(LLVMAttributeFunctionIndex),
                   {{lowering::Attribute::Cold, lowering::Attribute::NoUnwind,
                     lowering::Attribute::NoReturn}});
    declare_runtime("crux_allocate", ptr, {i64, i64, ptr, ptr, i32, i32});
    declare_runtime("crux_deallocate", none, {ptr, i64, i64, ptr});
    declare_runtime("crux_note_drop", none, {ptr});
}
LlvmSink::~LlvmSink() {
    adopt_unbegun();
    if (di) {
        api.LLVMDisposeDIBuilder(di);
    }
    api.LLVMDisposeBuilder(frame_builder);
    api.LLVMDisposeBuilder(builder);
    if (module) {
        api.LLVMDisposeModule(module);
    }
}
LLVMModuleRef LlvmSink::take() {
    if (di) {
        api.LLVMDIBuilderFinalize(di);
        api.LLVMDisposeDIBuilder(di);
        di = nullptr;
    }
    auto* built = module;
    module = nullptr;
    return built;
}
Ref LlvmSink::make(LLVMValueRef llvm_value, std::optional<bool> literal) {
    records.push_back({llvm_value, literal});
    return Ref{&records.back()};
}
Ref LlvmSink::make_address(LLVMValueRef llvm_value) {
    auto made = make(llvm_value);
    records.back().address = true;
    return made;
}
LLVMValueRef LlvmSink::value(Ref ref) const {
    if (!ref) {
        internal("use of a null IR value");
    }
    return static_cast<const Record*>(ref.p)->value;
}
const char* LlvmSink::temporary_name() {
    const auto number = temporary++;
    if (!keep_names) {
        return "";
    }
    name_buffer = "v" + std::to_string(number);
    return name_buffer.c_str();
}
const char* LlvmSink::local_name(const std::string& spelled) {
    if (!keep_names) {
        return "";
    }
    name_buffer = unsigiled(spelled);
    return name_buffer.c_str();
}

LLVMTypeRef LlvmSink::type(IrType ir) {
    const IrTypeNode* node = ir.operator->();
    auto found = types.find(node);
    if (found != types.end()) {
        return found->second;
    }
    LLVMTypeRef built = nullptr;
    switch (node->kind) {
    case IrTypeNode::Void:
        built = api.LLVMVoidTypeInContext(context);
        break;
    case IrTypeNode::Int:
        built = api.LLVMIntTypeInContext(context, node->bits);
        break;
    case IrTypeNode::Float:
        built = api.LLVMFloatTypeInContext(context);
        break;
    case IrTypeNode::Double:
        built = api.LLVMDoubleTypeInContext(context);
        break;
    case IrTypeNode::Half:
        built = api.LLVMHalfTypeInContext(context);
        break;
    case IrTypeNode::BFloat:
        built = api.LLVMBFloatTypeInContext(context);
        break;
    case IrTypeNode::Ptr:
        built = api.LLVMPointerTypeInContext(context, 0);
        break;
    case IrTypeNode::Array:
        built = api.LLVMArrayType2(type(node->element), node->length);
        break;
    case IrTypeNode::Vector:
        built = api.LLVMVectorType(type(node->element), static_cast<unsigned>(node->length));
        break;
    case IrTypeNode::Struct:
        if (node->named) {
            // The body arrives with named_type (a recursive struct may name itself through a
            // pointer only, so the opaque type is enough until then).
            built = api.LLVMStructCreateNamed(context, unsigiled(node->spelling).c_str());
        } else {
            std::vector<LLVMTypeRef> fields;
            fields.reserve(node->fields.size());
            for (auto field : node->fields) {
                fields.push_back(type(field));
            }
            built = api.LLVMStructTypeInContext(context, fields.data(),
                                                static_cast<unsigned>(fields.size()), 0);
        }
        break;
    }
    types.emplace(node, built);
    return built;
}
void LlvmSink::named_type(IrType named_struct, IrType struct_body) {
    std::vector<LLVMTypeRef> fields;
    fields.reserve(struct_body->fields.size());
    for (auto field : struct_body->fields) {
        fields.push_back(type(field));
    }
    api.LLVMStructSetBody(type(named_struct), fields.data(), static_cast<unsigned>(fields.size()),
                          0);
}

LLVMValueRef LlvmSink::floating_value(IrType ir, const std::string& bits) {
    // `0x` + the IEEE double's 16 hex digits (LLVM's spelling for float and double alike; a
    // float constant is a double that converts exactly). Checked digit by digit: stoull would
    // also take a sign, blanks or a second `0x`.
    if (bits.size() != 18 || bits.compare(0, 2, "0x") != 0 ||
        !std::all_of(bits.begin() + 2, bits.end(),
                     [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; })) {
        internal("floating constant " + bits);
    }
    const uint64_t pattern = std::stoull(bits.substr(2), nullptr, 16);
    if (ir->kind == IrTypeNode::Double) {
        // The exact bits: a signalling NaN stays signalling (ConstReal goes through a double).
        return api.LLVMConstFPFromBits(type(ir), &pattern);
    }
    // float: the double converts exactly except a signalling NaN, which the conversion quiets
    // (sNaN limit of ConstReal); lowering emits no float sNaN constant.
    return api.LLVMConstReal(type(ir), std::bit_cast<double>(pattern));
}
LLVMValueRef LlvmSink::init_value(IrType ir, const lowering::Init& init) {
    using Kind = lowering::Init::Kind;
    switch (init.kind) {
    case Kind::Integer:
        return api.LLVMConstIntOfString(type(ir), init.text.c_str(), 10);
    case Kind::Floating:
        return floating_value(ir, init.text);
    case Kind::Zero:
        return api.LLVMConstNull(type(ir));
    case Kind::Bytes:
        // DontNullTerminate = 0: `[n+1 x i8]` with the NUL, as init_spelling appends `\00`.
        return api.LLVMConstStringInContext2(context, init.text.data(), init.text.size(), 0);
    case Kind::Array: {
        std::vector<LLVMValueRef> elements;
        elements.reserve(init.elements.size());
        for (const auto& element : init.elements) {
            elements.push_back(init_value(init.element, element));
        }
        return api.LLVMConstArray2(type(init.element), elements.data(), elements.size());
    }
    case Kind::Address: {
        if (auto* g = api.LLVMGetNamedGlobal(module, unsigiled(init.text).c_str())) {
            return g;
        }
        throw std::logic_error("internal error: unknown global in initializer: " + init.text);
    }
    case Kind::Struct: {
        std::vector<LLVMValueRef> fields;
        fields.reserve(init.elements.size());
        for (size_t i = 0; i < init.elements.size(); ++i) {
            fields.push_back(init_value(init.element->fields[i], init.elements[i]));
        }
        if (init.element->named) {
            return api.LLVMConstNamedStruct(type(init.element), fields.data(),
                                            static_cast<unsigned>(fields.size()));
        }
        return api.LLVMConstStructInContext(context, fields.data(),
                                            static_cast<unsigned>(fields.size()), 0);
    }
    }
    throw std::logic_error("internal error: unknown initializer kind");
}
Ref LlvmSink::global(const std::string& name, const std::string& linkage, IrType ir,
                     const lowering::Init& init) {
    auto* variable = api.LLVMAddGlobal(module, type(ir), unsigiled(name).c_str());
    api.LLVMSetInitializer(variable, init_value(ir, init));
    std::istringstream tokens(linkage);
    std::string token;
    while (tokens >> token) {
        if (token == "private") {
            api.LLVMSetLinkage(variable, LLVMPrivateLinkage);
        } else if (token == "internal") {
            api.LLVMSetLinkage(variable, LLVMInternalLinkage);
        } else if (token == "unnamed_addr") {
            api.LLVMSetUnnamedAddress(variable, LLVMGlobalUnnamedAddr);
        } else if (token == "dllexport") {
            api.LLVMSetDLLStorageClass(variable, LLVMDLLExportStorageClass);
        } else if (token == "constant") {
            api.LLVMSetGlobalConstant(variable, 1);
        } else if (token == "global") {
            api.LLVMSetGlobalConstant(variable, 0);
        } else {
            std::string message = "global " + name;
            message += " linkage token ";
            message += token;
            internal(message);
        }
    }
    return make_address(variable);
}
lowering::Ref LlvmSink::external_global(const std::string& name, lowering::IrType ir,
                                        bool dllimport) {
    auto* variable = api.LLVMAddGlobal(module, type(ir), unsigiled(name).c_str());
    api.LLVMSetLinkage(variable, LLVMExternalLinkage);
    if (dllimport) {
        api.LLVMSetDLLStorageClass(variable, LLVMDLLImportStorageClass);
    }
    return make_address(variable);
}

lowering::Ref LlvmSink::static_storage(const std::string& name, lowering::IrType ir,
                                       const lowering::Init* init, bool writable, uint64_t align,
                                       lowering::ThreadLocal tls) {
    auto* variable = api.LLVMAddGlobal(module, type(ir), unsigiled(name).c_str());
    if (init) {
        api.LLVMSetInitializer(variable, init_value(ir, *init));
        api.LLVMSetGlobalConstant(variable, writable ? 0 : 1);
    }
    api.LLVMSetLinkage(variable, LLVMExternalLinkage);
    api.LLVMSetVisibility(variable, LLVMHiddenVisibility);
    api.LLVMSetAlignment(variable, static_cast<unsigned>(align));
    if (tls != lowering::ThreadLocal::none) {
        api.LLVMSetThreadLocalMode(variable, tls == lowering::ThreadLocal::local_exec
                                                 ? LLVMLocalExecTLSModel
                                                 : LLVMGeneralDynamicTLSModel);
    }
    return make_address(variable);
}

unsigned LlvmSink::attribute_kind(const char* name) {
    const std::string_view sv(name);
    auto found = attribute_kinds.find(sv);
    if (found == attribute_kinds.end()) {
        const unsigned kind = api.LLVMGetEnumAttributeKindForName(name, sv.size());
        // 0 = no such attribute in this LLVM: stop rather than drop it silently.
        if (kind == 0) {
            internal(std::string("LLVM has no attribute ") + name);
        }
        found = attribute_kinds.emplace(std::string(sv), kind).first;
    }
    return found->second;
}
LLVMAttributeRef LlvmSink::named_attribute(const char* name) {
    return api.LLVMCreateEnumAttribute(context, attribute_kind(name), 0);
}
LLVMAttributeRef LlvmSink::enum_attribute(lowering::Attribute attribute) {
    const auto idx = static_cast<size_t>(attribute);
    if (idx < enum_attr_cache.size() && enum_attr_cache[idx]) {
        return enum_attr_cache[idx];
    }
    // captures(none) is the integer attribute `captures` with CaptureInfo::none() = 0.
    LLVMAttributeRef attr = (attribute == lowering::Attribute::CapturesNone)
                                ? api.LLVMCreateEnumAttribute(context, attribute_kind("captures"), 0)
                                : named_attribute(lowering::text(attribute));
    if (idx < enum_attr_cache.size()) {
        enum_attr_cache[idx] = attr;
    }
    return attr;
}
void LlvmSink::add_attributes(LLVMValueRef function_value, LLVMValueRef call_value, unsigned index,
                              const lowering::Attributes& attributes) {
    if (attributes.empty()) {
        return;
    }
    const auto add = [&](LLVMAttributeRef attribute) {
        if (call_value) {
            api.LLVMAddCallSiteAttribute(call_value, index, attribute);
        } else {
            api.LLVMAddAttributeAtIndex(function_value, index, attribute);
        }
    };
    for (auto kind : attributes.kinds) {
        add(enum_attribute(kind));
    }
    for (const auto& [key, text] : attributes.strings) {
        add(api.LLVMCreateStringAttribute(context, key.data(), static_cast<unsigned>(key.size()),
                                          text.data(), static_cast<unsigned>(text.size())));
    }
    if (attributes.byval) {
        if (attr_byval == 0) {
            attr_byval = attribute_kind("byval");
        }
        if (attr_align == 0) {
            attr_align = attribute_kind("align");
        }
        add(api.LLVMCreateTypeAttribute(context, attr_byval, type(attributes.byval)));
        add(api.LLVMCreateEnumAttribute(context, attr_align, attributes.byval_align));
    }
    if (attributes.stack_align != 0) {
        if (attr_alignstack == 0) {
            attr_alignstack = attribute_kind("alignstack");
        }
        add(api.LLVMCreateEnumAttribute(context, attr_alignstack, attributes.stack_align));
    }
    if (attributes.align != 0) {
        if (attr_align == 0) {
            attr_align = attribute_kind("align");
        }
        add(api.LLVMCreateEnumAttribute(context, attr_align, attributes.align));
    }
    if (attributes.dereferenceable != 0) {
        if (attr_deref == 0) {
            attr_deref = attribute_kind("dereferenceable");
        }
        add(api.LLVMCreateEnumAttribute(context, attr_deref, attributes.dereferenceable));
    }
}
void LlvmSink::add_signature_attributes(LLVMValueRef function_value, LLVMValueRef call_value,
                                        const lowering::Callee& callee) {
    add_attributes(function_value, call_value, LLVMAttributeReturnIndex, callee.result_attributes);
    if (callee.call_conv != 0) {
        // H6.1: a foreign convention other than the target's C (abi_call_conv), on the
        // definition / declaration and on every call, as TextSink prints it.
        if (call_value) {
            api.LLVMSetInstructionCallConv(call_value, callee.call_conv);
        } else {
            api.LLVMSetFunctionCallConv(function_value, callee.call_conv);
        }
    }
    const unsigned first = callee.sret ? 2 : 1;
    if (callee.sret) {
        if (attr_sret == 0) {
            attr_sret = attribute_kind("sret");
        }
        auto* noalias = enum_attribute(lowering::Attribute::NoAlias);
        auto* sret = api.LLVMCreateTypeAttribute(context, attr_sret, type(callee.sret));
        if (call_value) {
            api.LLVMAddCallSiteAttribute(call_value, 1, noalias);
            api.LLVMAddCallSiteAttribute(call_value, 1, sret);
        } else {
            api.LLVMAddAttributeAtIndex(function_value, 1, noalias);
            api.LLVMAddAttributeAtIndex(function_value, 1, sret);
        }
        if (!callee.sret_attributes.empty()) {
            add_attributes(function_value, call_value, 1, callee.sret_attributes);
        }
    }
    for (size_t i = 0; i < callee.param_attributes.size(); ++i) {
        if (!callee.param_attributes[i].empty()) {
            add_attributes(function_value, call_value, first + static_cast<unsigned>(i),
                           callee.param_attributes[i]);
        }
    }
}
LLVMValueRef LlvmSink::function(const lowering::Callee& callee) {
    const std::string& sym = lowering::symbol_of(callee);
    if (const auto it = functions_by_name.find(sym); it != functions_by_name.end()) {
        return it->second;
    }
    if (auto* found = api.LLVMGetNamedFunction(module, sym.c_str())) {
        functions_by_name.emplace(sym, found);
        return found;
    }
    LLVMTypeRef small_params[16];
    std::vector<LLVMTypeRef> heap_params;
    const size_t count = callee.variadic ? callee.fixed : callee.params.size();
    const size_t total = count + (callee.sret ? 1 : 0);
    LLVMTypeRef* param_data = small_params;
    if (total > std::size(small_params)) {
        heap_params.resize(total);
        param_data = heap_params.data();
    }
    size_t idx = 0;
    if (callee.sret) {
        param_data[idx++] = api.LLVMPointerTypeInContext(context, 0);
    }
    // H9.1a: a variadic declares only its fixed params (`i32 (ptr, ...)`).
    for (size_t i = 0; i < count; ++i) {
        param_data[idx++] = type(callee.params[i]);
    }
    auto* signature = api.LLVMFunctionType(type(callee.result), param_data,
                                           static_cast<unsigned>(total), callee.variadic ? 1 : 0);
    auto* created = api.LLVMAddFunction(module, sym.c_str(), signature);
    add_signature_attributes(created, nullptr, callee);
    functions_by_name.emplace(sym, created);
    return created;
}
void LlvmSink::declare(const lowering::Callee& callee) {
    function(callee);
}
void LlvmSink::declare_external(const lowering::Callee& callee) {
    // Hidden implies dso_local (GlobalValue::isImplicitDSOLocal): a direct call, never the GOT.
    // R6a.1: a foreign (`extern C`) symbol may live in a shared library: default visibility.
    auto* declared = function(callee);
    if (!callee.foreign) {
        api.LLVMSetVisibility(declared, LLVMHiddenVisibility);
    }
}
void LlvmSink::enable_debug(LoweringOptions::Debug level) {
    if (level == LoweringOptions::Debug::None) {
        return;
    }
    // Lines and full share line tables until H1.2 adds types + variables (full = Full kind).
    di_kind = level == LoweringOptions::Debug::Full ? LLVMDWARFEmissionFull
                                                    : LLVMDWARFEmissionLineTablesOnly;
    di = api.LLVMCreateDIBuilder(module);
    auto* i32 = api.LLVMIntTypeInContext(context, 32);
    const auto flag = [&](const char* key, unsigned long long value) {
        api.LLVMAddModuleFlag(module, LLVMModuleFlagBehaviorWarning, key, std::strlen(key),
                              api.LLVMValueAsMetadata(api.LLVMConstInt(i32, value, 0)));
    };
    // D287: clang's flags, all Warning (the C enum has no Max; cruxc never IR-links).
    if (codeview) {
        flag("CodeView", 1);
        flag("CodeViewGHash", 1);
    } else {
        flag("Dwarf Version", 5);
    }
    flag("Debug Info Version", api.LLVMDebugMetadataVersion());
}
void LlvmSink::debug_file(const std::string& directory, const std::string& file) {
    if (!di) {
        return;
    }
    auto& found = di_files[{directory, file}];
    if (!found) {
        found = api.LLVMDIBuilderCreateFile(di, file.data(), file.size(), directory.data(),
                                            directory.size());
    }
    di_file = found;
    if (!di_unit) {
        // One compile unit per module (CGU), named after its first file.
        static constexpr std::string_view producer = "cruxc";
        di_unit = api.LLVMDIBuilderCreateCompileUnit(di, LLVMDWARFSourceLanguageC11, di_file,
                                                     producer.data(), producer.size(), 0, "", 0, 0,
                                                     "", 0, di_kind, 0, 0, 0, "", 0, "", 0);
        di_subroutine =
            api.LLVMDIBuilderCreateSubroutineType(di, di_file, nullptr, 0, LLVMDIFlagZero);
    }
}
void LlvmSink::debug_function(const std::string& name, const std::string& link_name, size_t line,
                              const lowering::DebugSignature& signature) {
    if (!di || !di_file || !current) {
        return;
    }
    // H1.2c (D293): return type (null = void) then the parameters; empty (lines) = `void ()`.
    auto* subroutine = di_subroutine;
    if (!signature.empty()) {
        std::vector<LLVMMetadataRef> described;
        described.reserve(signature.size());
        for (const auto& type : signature) {
            described.push_back(type ? debug_type(*type) : nullptr);
        }
        subroutine = api.LLVMDIBuilderCreateSubroutineType(
            di, di_file, described.data(), static_cast<unsigned>(described.size()), LLVMDIFlagZero);
    }
    const auto at = static_cast<unsigned>(line);
    auto* subprogram = api.LLVMDIBuilderCreateFunction(
        di, di_file, name.data(), name.size(), link_name.data(), link_name.size(), di_file, at,
        subroutine, 0, 1, at, LLVMDIFlagPrototyped, 0);
    api.LLVMSetSubprogram(current, subprogram);
    di_scopes.assign(1, subprogram);
    frame_location = api.LLVMDIBuilderCreateDebugLocation(context, at, 0, subprogram, nullptr);
    api.LLVMSetCurrentDebugLocation2(frame_builder, frame_location);
    location(line, 1);
}
void LlvmSink::artificial_subprogram(LLVMValueRef function, const std::string& link_name) {
    if (!di || !di_file) {
        return;
    }
    auto* subprogram = api.LLVMDIBuilderCreateFunction(
        di, di_file, link_name.data(), link_name.size(), link_name.data(), link_name.size(),
        di_file, 0, di_subroutine, 0, 1, 0,
        static_cast<LLVMDIFlags>(LLVMDIFlagArtificial | LLVMDIFlagPrototyped), 0);
    api.LLVMSetSubprogram(function, subprogram);
    di_scopes.assign(1, subprogram);
    di_line = di_column = 0;
    frame_location = api.LLVMDIBuilderCreateDebugLocation(context, 0, 0, subprogram, nullptr);
    api.LLVMSetCurrentDebugLocation2(frame_builder, frame_location);
    api.LLVMSetCurrentDebugLocation2(builder, frame_location);
}
void LlvmSink::debug_artificial(const std::string& link_name) {
    if (current) {
        artificial_subprogram(current, link_name);
    }
}
LLVMMetadataRef LlvmSink::debug_type(const lowering::DebugType& type) {
    using lowering::DebugType;
    if (auto found = di_types.find(type.key); found != di_types.end()) {
        return found->second;
    }
    LLVMMetadataRef made = nullptr;
    // DWARF base type encodings (DW_ATE_*); u8 stays unsigned so it prints as a number.
    const auto basic = [&](unsigned encoding) {
        return api.LLVMDIBuilderCreateBasicType(di, type.name.data(), type.name.size(),
                                                type.size_bits, encoding, LLVMDIFlagZero);
    };
    switch (type.kind) {
    case DebugType::Signed:
        made = basic(0x05);
        break;
    case DebugType::Unsigned:
        made = basic(0x07);
        break;
    case DebugType::Boolean:
        made = basic(0x02);
        break;
    case DebugType::Float:
        made = basic(0x04);
        break;
    case DebugType::Character:
        made = basic(0x10); // DW_ATE_UTF: a Unicode scalar value
        break;
    case DebugType::Reference:
        if (codeview) {
            // The C API's reference type carries no size, and CodeView reads size != 64 as a
            // 32-bit near pointer (VS / cdb / WinDbg would read 4 bytes): a sized pointer named
            // `&T` / `&mut T`, as rustc does.
            made = api.LLVMDIBuilderCreatePointerType(di, debug_type(*type.target), type.size_bits,
                                                      type.align_bits, 0, type.name.data(),
                                                      type.name.size());
        } else {
            // DW_TAG_reference_type for `&T` and `&mut T` (both non-null, auto-dereferenced).
            made = api.LLVMDIBuilderCreateReferenceType(di, 0x10, debug_type(*type.target));
        }
        break;
    case DebugType::Typedef:
        made = api.LLVMDIBuilderCreateTypedef(di, debug_type(*type.target), type.name.data(),
                                              type.name.size(), di_file, 0, di_file, 0);
        break;
    case DebugType::Pointer:
        made = api.LLVMDIBuilderCreatePointerType(di, debug_type(*type.target), type.size_bits,
                                                  type.align_bits, 0, type.name.data(),
                                                  type.name.size());
        break;
    case DebugType::Enumeration: {
        std::vector<LLVMMetadataRef> enumerators;
        enumerators.reserve(type.enumerators.size());
        const LLVMBool is_unsigned = type.enum_signed ? 0 : 1;
        for (const auto& [name, number] : type.enumerators) {
            enumerators.push_back(api.LLVMDIBuilderCreateEnumerator(di, name.data(), name.size(),
                                                                    number, is_unsigned));
        }
        const std::string underlying =
            std::string(type.enum_signed ? "i" : "u") + std::to_string(type.size_bits);
        made = api.LLVMDIBuilderCreateEnumerationType(
            di, di_file, type.name.data(), type.name.size(), di_file, 0, type.size_bits,
            type.align_bits, enumerators.data(), static_cast<unsigned>(enumerators.size()),
            api.LLVMDIBuilderCreateBasicType(di, underlying.data(), underlying.size(),
                                             type.size_bits, type.enum_signed ? 0x05 : 0x07,
                                             LLVMDIFlagZero));
        break;
    }
    case DebugType::Array: {
        auto* subrange =
            api.LLVMDIBuilderGetOrCreateSubrange(di, 0, static_cast<int64_t>(type.count));
        made = api.LLVMDIBuilderCreateArrayType(di, type.size_bits, type.align_bits,
                                                debug_type(*type.target), &subrange, 1);
        break;
    }
    case DebugType::Forward: {
        if (di_open.count(type.key) == 0) {
            // Not inside its definition (a cached `own T` reused later): describe it in full.
            return debug_type(*type.definition);
        }
        if (auto found = di_forwards.find(type.key); found != di_forwards.end()) {
            return found->second;
        }
        // DW_TAG_structure_type forward declaration, replaced once the composite is built.
        auto* forward = api.LLVMDIBuilderCreateReplaceableCompositeType(
            di, 0x13, type.name.data(), type.name.size(), di_file, di_file, 0, 0, type.size_bits,
            type.align_bits, LLVMDIFlagZero, type.key.data(), type.key.size());
        di_forwards.emplace(type.key, forward);
        return forward;
    }
    case DebugType::Struct:
    case DebugType::Opaque: {
        di_open.insert(type.key);
        std::vector<LLVMMetadataRef> members;
        members.reserve(type.members.size());
        for (const auto& member : type.members) {
            if (member.bit_size != 0) {
                // H3.3a: DW_TAG_member with DW_AT_bit_size / CodeView LF_BITFIELD.
                members.push_back(api.LLVMDIBuilderCreateBitFieldMemberType(
                    di, di_file, member.name.data(), member.name.size(), di_file, 0,
                    member.bit_size, member.offset_bits, member.storage_offset_bits, LLVMDIFlagZero,
                    debug_type(*member.type)));
                continue;
            }
            members.push_back(api.LLVMDIBuilderCreateMemberType(
                di, di_file, member.name.data(), member.name.size(), di_file, 0,
                member.type->size_bits, member.type->align_bits, member.offset_bits, LLVMDIFlagZero,
                debug_type(*member.type)));
        }
        made = api.LLVMDIBuilderCreateStructType(
            di, di_file, type.name.data(), type.name.size(), di_file, 0, type.size_bits,
            type.align_bits, LLVMDIFlagZero, nullptr, members.data(),
            static_cast<unsigned>(members.size()), 0, nullptr, type.key.data(), type.key.size());
        di_open.erase(type.key);
        if (auto forward = di_forwards.find(type.key); forward != di_forwards.end()) {
            api.LLVMMetadataReplaceAllUsesWith(forward->second, made);
            di_forwards.erase(forward);
        }
        break;
    }
    }
    di_types.emplace(type.key, made);
    return made;
}
void LlvmSink::debug_variable(const std::string& name, size_t line, size_t column,
                              const lowering::DebugType& type, lowering::Ref storage,
                              unsigned argument) {
    if (!di || di_scopes.empty() || di_kind != LLVMDWARFEmissionFull) {
        return;
    }
    auto* block = api.LLVMGetInsertBlock(builder);
    if (!block) {
        return;
    }
    const auto at = static_cast<unsigned>(line);
    auto* scope = argument ? di_scopes.front() : di_scopes.back();
    auto* described = debug_type(type);
    // CodeView: an aggregate parameter not 1, 2, 4 or 8 bytes is by reference in the MSVC ABI,
    // so cdb reads a param S_LOCAL of that type as the hidden pointer and dereferences our
    // copy's bytes. Crux spills the value into a frame slot: describe it as a local there.
    const bool aggregate =
        type.kind == lowering::DebugType::Struct || type.kind == lowering::DebugType::Array ||
        type.kind == lowering::DebugType::Typedef || type.kind == lowering::DebugType::Forward;
    const auto bits = type.size_bits;
    if (codeview && aggregate && bits != 8 && bits != 16 && bits != 32 && bits != 64) {
        argument = 0;
    }
    auto* variable =
        argument ? api.LLVMDIBuilderCreateParameterVariable(di, scope, name.data(), name.size(),
                                                            argument, di_file, at, described, 1,
                                                            LLVMDIFlagZero)
                 : api.LLVMDIBuilderCreateAutoVariable(di, scope, name.data(), name.size(), di_file,
                                                       at, described, 1, LLVMDIFlagZero, 0);
    auto* location = api.LLVMDIBuilderCreateDebugLocation(
        context, at, static_cast<unsigned>(column), scope, nullptr);
    api.LLVMDIBuilderInsertDeclareRecordAtEnd(di, value(storage), variable,
                                              api.LLVMDIBuilderCreateExpression(di, nullptr, 0),
                                              location, block);
}
void LlvmSink::apply_location() {
    if (di_scopes.empty() || di_line == 0) {
        return;
    }
    api.LLVMSetCurrentDebugLocation2(
        builder, api.LLVMDIBuilderCreateDebugLocation(context, di_line, di_column, di_scopes.back(),
                                                      nullptr));
}
void LlvmSink::location(size_t line, size_t column) {
    di_line = static_cast<unsigned>(line);
    // CodeView: no columns on instruction locations (clang-cl's -gno-column-info default).
    // A column change starts a new line record, and cdb reads two records of one line as an
    // ambiguous `bp file:line` (e.g. a check's branch and the `ret` both on line 4).
    di_column = codeview ? 0 : static_cast<unsigned>(column);
    apply_location();
}
void LlvmSink::scope_open(size_t line, size_t column) {
    if (di_scopes.empty()) {
        return;
    }
    di_scopes.push_back(api.LLVMDIBuilderCreateLexicalBlock(
        di, di_scopes.back(), di_file, static_cast<unsigned>(line), static_cast<unsigned>(column)));
    apply_location();
}
void LlvmSink::scope_close() {
    if (di_scopes.size() > 1) {
        di_scopes.pop_back();
        apply_location();
    }
}
void LlvmSink::entry_point(const lowering::Callee& main, const lowering::Attributes& attributes,
                           const lowering::StartupHooks& hooks) {
    if (di) {
        di_scopes.clear();
        api.LLVMSetCurrentDebugLocation2(builder, nullptr);
    }
    auto* i32 = api.LLVMIntTypeInContext(context, 32);
    auto* ptr = api.LLVMPointerTypeInContext(context, 0);
    LLVMTypeRef main_params[] = {i32, ptr};
    auto* entry_function = api.LLVMAddFunction(
        module, "main",
        api.LLVMFunctionType(i32, hooks.takes_arguments() ? main_params : nullptr,
                             hooks.takes_arguments() ? 2 : 0, 0));
    add_attributes(entry_function, nullptr, static_cast<unsigned>(LLVMAttributeFunctionIndex),
                   attributes);
    api.LLVMPositionBuilderAtEnd(
        builder, api.LLVMAppendBasicBlockInContext(context, entry_function, "entry"));
    // The shim calls Crux `main` (which has a subprogram): its own artificial one gives the
    // call a location, so the call stays valid when `main` is inlined into it at O2.
    artificial_subprogram(entry_function, "main");
    // R6a.3 (D982 / D844): runtime/args.c hooks before `main`.
    const auto hook = [&](const char* name, LLVMValueRef* args, unsigned count) {
        auto* type =
            api.LLVMFunctionType(api.LLVMVoidTypeInContext(context), main_params, count, 0);
        auto* target = api.LLVMGetNamedFunction(module, name);
        if (!target) {
            target = api.LLVMAddFunction(module, name, type);
        }
        api.LLVMBuildCall2(builder, type, target, args, count, "");
    };
    if (hooks.takes_arguments()) {
        for (unsigned i = 0; i < 2; ++i) {
            const auto* spelled = local_name(i == 0 ? "%argc" : "%argv");
            api.LLVMSetValueName2(api.LLVMGetParam(entry_function, i), spelled,
                                  std::strlen(spelled));
        }
    }
    if (hooks.args) {
        LLVMValueRef args[] = {api.LLVMGetParam(entry_function, 0),
                               api.LLVMGetParam(entry_function, 1)};
        hook("crux_rt_set_args", args, 2);
    }
    if (hooks.ignore_sigpipe) {
        hook("crux_rt_ignore_sigpipe", nullptr, 0);
    }
    if (hooks.main_thread) {
        hook("crux_rt_record_main_thread", nullptr, 0); // std::thread (D-R8.10)
    }
    if (hooks.executable) {
        hook("crux_rt_mark_executable", nullptr, 0);
    }
    if (!hooks.panic_hook.empty()) {
        LLVMTypeRef panic_params[] = {ptr};
        auto* void_type = api.LLVMVoidTypeInContext(context);
        auto* set_type = api.LLVMFunctionType(void_type, panic_params, 1, 0);
        auto* set_target = api.LLVMGetNamedFunction(module, "crux_rt_set_panic_hook");
        if (!set_target) {
            set_target = api.LLVMAddFunction(module, "crux_rt_set_panic_hook", set_type);
        }
        auto* hook_target = api.LLVMGetNamedFunction(module, hooks.panic_hook.c_str());
        if (!hook_target) {
            hook_target = api.LLVMAddFunction(module, hooks.panic_hook.c_str(), set_type);
        }
        LLVMValueRef hook_arg = hook_target;
        api.LLVMBuildCall2(builder, set_type, set_target, &hook_arg, 1, "");
    }
    auto* callee = function(main);
    auto* signature = api.LLVMGlobalGetValueType(callee);
    const bool integer = main.result->kind == IrTypeNode::Int;
    const bool returns_status = integer && main.result->bits == 32;
    auto* status = api.LLVMBuildCall2(builder, signature, callee, nullptr, 0,
                                      returns_status ? local_name("%status")
                                      : integer      ? local_name("%result")
                                                     : "");
    if (integer && !returns_status) {
        // SO.2 (D-B4): any integer status, converted to the C `int` exit code.
        const auto* name = local_name("%status");
        const auto op = main.result->bits > 32 ? LLVMTrunc
                        : hooks.signed_status  ? LLVMSExt
                                               : LLVMZExt;
        status = api.LLVMBuildCast(builder, op, status, i32, name);
    }
    api.LLVMBuildRet(builder, integer ? status : api.LLVMConstInt(i32, 0, 0));
}
void LlvmSink::test_entry_point(const std::vector<lowering::Callee>& tests, const std::string& list,
                                const lowering::Attributes& attributes) {
    if (di) {
        di_scopes.clear();
        api.LLVMSetCurrentDebugLocation2(builder, nullptr);
    }
    auto* i32 = api.LLVMIntTypeInContext(context, 32);
    auto* i64 = api.LLVMIntTypeInContext(context, 64);
    auto* ptr = api.LLVMPointerTypeInContext(context, 0);
    const auto constant_global = [&](const char* name, LLVMTypeRef global_type,
                                     LLVMValueRef value) {
        auto* variable = api.LLVMAddGlobal(module, global_type, name);
        api.LLVMSetInitializer(variable, value);
        api.LLVMSetLinkage(variable, LLVMPrivateLinkage);
        api.LLVMSetUnnamedAddress(variable, LLVMGlobalUnnamedAddr);
        api.LLVMSetGlobalConstant(variable, 1);
        return variable;
    };
    std::vector<LLVMValueRef> functions;
    functions.reserve(tests.size());
    for (const auto& test : tests) {
        functions.push_back(function(test));
    }
    auto* table_type = api.LLVMArrayType2(ptr, functions.size());
    auto* table = constant_global(
        ".test.table", table_type,
        functions.empty() ? api.LLVMConstNull(table_type)
                          : api.LLVMConstArray2(ptr, functions.data(), functions.size()));
    auto* text = constant_global(
        ".test.list", api.LLVMArrayType2(api.LLVMIntTypeInContext(context, 8), list.size() + 1),
        api.LLVMConstStringInContext2(context, list.data(), list.size(), 0));
    LLVMTypeRef runner_params[] = {i32, ptr, i64, ptr, ptr};
    auto* runner_type = api.LLVMFunctionType(i32, runner_params, 5, 0);
    auto* runner = api.LLVMAddFunction(module, "crux_test_main", runner_type);
    LLVMTypeRef main_params[] = {i32, ptr};
    auto* shim = api.LLVMAddFunction(module, "main", api.LLVMFunctionType(i32, main_params, 2, 0));
    add_attributes(shim, nullptr, static_cast<unsigned>(LLVMAttributeFunctionIndex), attributes);
    api.LLVMPositionBuilderAtEnd(builder,
                                 api.LLVMAppendBasicBlockInContext(context, shim, "entry"));
    artificial_subprogram(shim, "main");
    for (unsigned i = 0; i < 2; ++i) {
        const auto* spelled = local_name(i == 0 ? "%argc" : "%argv");
        api.LLVMSetValueName2(api.LLVMGetParam(shim, i), spelled, std::strlen(spelled));
    }
    LLVMValueRef args[] = {api.LLVMGetParam(shim, 0), api.LLVMGetParam(shim, 1),
                           api.LLVMConstInt(i64, tests.size(), 0), table, text};
    auto* status = api.LLVMBuildCall2(builder, runner_type, runner, args, 5, local_name("%status"));
    api.LLVMBuildRet(builder, status);
}
void LlvmSink::bench_entry_point(const std::vector<lowering::Callee>& benches,
                                 const std::string& list, const lowering::Attributes& attributes) {
    if (di) {
        di_scopes.clear();
        api.LLVMSetCurrentDebugLocation2(builder, nullptr);
    }
    auto* i32 = api.LLVMIntTypeInContext(context, 32);
    auto* i64 = api.LLVMIntTypeInContext(context, 64);
    auto* ptr = api.LLVMPointerTypeInContext(context, 0);
    const auto constant_global = [&](const char* name, LLVMTypeRef global_type, LLVMValueRef val) {
        auto* variable = api.LLVMAddGlobal(module, global_type, name);
        api.LLVMSetInitializer(variable, val);
        api.LLVMSetLinkage(variable, LLVMPrivateLinkage);
        api.LLVMSetUnnamedAddress(variable, LLVMGlobalUnnamedAddr);
        api.LLVMSetGlobalConstant(variable, 1);
        return variable;
    };
    std::vector<LLVMValueRef> functions;
    functions.reserve(benches.size());
    for (const auto& bench : benches) {
        functions.push_back(function(bench));
    }
    auto* table_type = api.LLVMArrayType2(ptr, functions.size());
    auto* table = constant_global(
        ".bench.table", table_type,
        functions.empty() ? api.LLVMConstNull(table_type)
                          : api.LLVMConstArray2(ptr, functions.data(), functions.size()));
    auto* text = constant_global(
        ".bench.list", api.LLVMArrayType2(api.LLVMIntTypeInContext(context, 8), list.size() + 1),
        api.LLVMConstStringInContext2(context, list.data(), list.size(), 0));
    LLVMTypeRef runner_params[] = {i32, ptr, i64, ptr, ptr};
    auto* runner_type = api.LLVMFunctionType(i32, runner_params, 5, 0);
    auto* runner = api.LLVMAddFunction(module, "crux_bench_main", runner_type);
    LLVMTypeRef main_params[] = {i32, ptr};
    auto* shim = api.LLVMAddFunction(module, "main", api.LLVMFunctionType(i32, main_params, 2, 0));
    add_attributes(shim, nullptr, static_cast<unsigned>(LLVMAttributeFunctionIndex), attributes);
    api.LLVMPositionBuilderAtEnd(builder,
                                 api.LLVMAppendBasicBlockInContext(context, shim, "entry"));
    artificial_subprogram(shim, "main");
    for (unsigned i = 0; i < 2; ++i) {
        const auto* spelled = local_name(i == 0 ? "%argc" : "%argv");
        api.LLVMSetValueName2(api.LLVMGetParam(shim, i), spelled, std::strlen(spelled));
    }
    LLVMValueRef args[] = {api.LLVMGetParam(shim, 0), api.LLVMGetParam(shim, 1),
                           api.LLVMConstInt(i64, benches.size(), 0), table, text};
    auto* status = api.LLVMBuildCall2(builder, runner_type, runner, args, 5, local_name("%status"));
    api.LLVMBuildRet(builder, status);
}
void LlvmSink::fuzz_entry_point(const lowering::Callee& target,
                                const lowering::Attributes& attributes) {
    if (di) {
        di_scopes.clear();
        api.LLVMSetCurrentDebugLocation2(builder, nullptr);
    }
    auto* i32 = api.LLVMIntTypeInContext(context, 32);
    LLVMTypeRef params[] = {api.LLVMPointerTypeInContext(context, 0),
                            api.LLVMIntTypeInContext(context, 64)};
    auto* shim = api.LLVMAddFunction(module, "LLVMFuzzerTestOneInput",
                                     api.LLVMFunctionType(i32, params, 2, 0));
    add_attributes(shim, nullptr, static_cast<unsigned>(LLVMAttributeFunctionIndex), attributes);
    api.LLVMPositionBuilderAtEnd(builder,
                                 api.LLVMAppendBasicBlockInContext(context, shim, "entry"));
    // As for `main`: an artificial subprogram keeps the call located when the target inlines.
    artificial_subprogram(shim, "LLVMFuzzerTestOneInput");
    for (unsigned i = 0; i < 2; ++i) {
        const auto* spelled = local_name(i == 0 ? "%data" : "%size");
        api.LLVMSetValueName2(api.LLVMGetParam(shim, i), spelled, std::strlen(spelled));
    }
    auto* callee = function(target);
    LLVMValueRef args[] = {api.LLVMGetParam(shim, 0), api.LLVMGetParam(shim, 1)};
    auto* call_inst =
        api.LLVMBuildCall2(builder, api.LLVMGlobalGetValueType(callee), callee, args, 2, "");
    add_signature_attributes(nullptr, call_inst, target);
    api.LLVMBuildRet(builder, api.LLVMConstInt(i32, 0, 0));
}

void LlvmSink::define(const std::string& linkage, const lowering::Callee& callee,
                      const std::vector<lowering::Parameter>& parameter_list,
                      const lowering::Attributes& attributes) {
    current = function(callee);
    if (di) {
        // A function without debug_function() (drop helper, fault) has no subprogram: no
        // position of another function may reach it.
        di_scopes.clear();
        frame_location = nullptr;
        di_line = di_column = 0;
        api.LLVMSetCurrentDebugLocation2(builder, nullptr);
        api.LLVMSetCurrentDebugLocation2(frame_builder, nullptr);
    }
    if (linkage == "internal") {
        api.LLVMSetLinkage(current, LLVMInternalLinkage);
    } else if (linkage == "private") {
        api.LLVMSetLinkage(current, LLVMPrivateLinkage);
    } else if (linkage == "external") {
        // R6a.1 `export C fn`: external linkage, default visibility (the LLVM default).
    } else if (linkage == "dllexport") {
        // RF2.a1: an `export C fn` of a Windows DLL.
        api.LLVMSetDLLStorageClass(current, LLVMDLLExportStorageClass);
    } else if (linkage == "hidden") {
        // A function other CGUs call (D34): external linkage (the default), hidden visibility.
        api.LLVMSetVisibility(current, LLVMHiddenVisibility);
    } else if (linkage == "linkonce_odr hidden") {
        // A drop helper every CGU that needs it defines (D34): the linker keeps one copy.
        api.LLVMSetLinkage(current, LLVMLinkOnceODRLinkage);
        api.LLVMSetVisibility(current, LLVMHiddenVisibility);
        if (comdats) {
            api.LLVMSetComdat(
                current, api.LLVMGetOrInsertComdat(module, lowering::symbol_of(callee).c_str()));
        }
    } else {
        internal("define @" + lowering::symbol_of(callee) + " linkage " + linkage);
    }
    add_attributes(current, nullptr, static_cast<unsigned>(LLVMAttributeFunctionIndex), attributes);
    parameters.clear();
    unsigned index = 0;
    if (callee.sret) {
        auto* sret = api.LLVMGetParam(current, index++);
        const auto* spelled = local_name("%ret");
        api.LLVMSetValueName2(sret, spelled, std::strlen(spelled));
        parameters["%ret"] = make(sret);
    }
    for (const auto& parameter_entry : parameter_list) {
        add_attributes(current, nullptr, index + 1, parameter_entry.attributes);
        auto* argument = api.LLVMGetParam(current, index++);
        const auto* spelled = local_name(parameter_entry.name);
        api.LLVMSetValueName2(argument, spelled, std::strlen(spelled));
        parameters[parameter_entry.name] = make(argument);
    }
}
void LlvmSink::open(const std::string& name, IrType) {
    if (!current) {
        internal("body of @" + name + " opened without a definition");
    }
    entry = api.LLVMAppendBasicBlockInContext(context, current, "entry");
    api.LLVMPositionBuilderAtEnd(builder, entry);
    frame_end = nullptr;
    temporary = 0;
    labels.clear();
    // The builder names the first block `entry` (FunctionBuilder::open); a phi or branch may
    // name it like any other label.
    labels.emplace("entry", std::make_pair(entry, true));
}
void LlvmSink::close() {
    for (const auto& [label, state] : labels) {
        if (!state.second) {
            const auto message = "branch to %" + label + ", which never begins";
            adopt_unbegun();
            internal(message);
        }
    }
    current = nullptr;
    entry = nullptr;
    frame_end = nullptr;
    parameters.clear();
    labels.clear();
}
void LlvmSink::adopt_unbegun() {
    if (!current) {
        return;
    }
    // A label referenced but never begun is a detached block a terminator still uses. Deleting it
    // is unsafe (LLVMDeleteBasicBlock erases from a parent it lacks, and the branch would dangle);
    // owned by the function, it goes with the module, which drops every use before freeing.
    for (auto& [label, state] : labels) {
        if (!state.second) {
            api.LLVMAppendExistingBasicBlock(current, state.first);
            state.second = true;
        }
    }
}
LLVMBasicBlockRef LlvmSink::block(const std::string& label) {
    auto found = labels.find(label);
    if (found == labels.end()) {
        auto* created = api.LLVMCreateBasicBlockInContext(context, keep_names ? label.c_str() : "");
        found = labels.emplace(label, std::make_pair(created, false)).first;
    }
    return found->second.first;
}
void LlvmSink::begin(const std::string& label) {
    auto* target = block(label);
    labels[label].second = true;
    api.LLVMAppendExistingBasicBlock(current, target);
    api.LLVMPositionBuilderAtEnd(builder, target);
}
Ref LlvmSink::parameter(const std::string& name) {
    auto found = parameters.find(name);
    if (found == parameters.end()) {
        internal("no parameter " + name);
    }
    return found->second;
}
void LlvmSink::position_frame() {
    auto* next =
        frame_end ? api.LLVMGetNextInstruction(frame_end) : api.LLVMGetFirstInstruction(entry);
    if (next) {
        api.LLVMPositionBuilderBefore(frame_builder, next);
    } else {
        api.LLVMPositionBuilderAtEnd(frame_builder, entry);
    }
    if (di) {
        // Positioning before an instruction takes its location; slots keep the declaration's.
        api.LLVMSetCurrentDebugLocation2(frame_builder, frame_location);
    }
}
Ref LlvmSink::frame_alloca(const std::string& slot, IrType ir) {
    position_frame();
    frame_end = api.LLVMBuildAlloca(frame_builder, type(ir), local_name(slot));
    return make(frame_end);
}
void LlvmSink::frame_store(Ref stored, IrType, Ref dest) {
    position_frame();
    frame_end = api.LLVMBuildStore(frame_builder, value(stored), value(dest));
}

Ref LlvmSink::integer(IrType ir, const std::string& digits) {
    std::optional<bool> literal;
    if (digits.size() == 1 && (digits[0] == '0' || digits[0] == '1')) {
        literal = (digits[0] == '1');
    }
    LLVMValueRef cv = nullptr;
    if (ir->bits <= 64 && !digits.empty()) {
        if (digits[0] == '-') {
            int64_t sval = 0;
            const auto [ptr, ec] =
                std::from_chars(digits.data(), digits.data() + digits.size(), sval);
            if (ec == std::errc{} && ptr == digits.data() + digits.size()) {
                cv = api.LLVMConstInt(type(ir), static_cast<unsigned long long>(sval), 1);
            }
        } else {
            uint64_t uval = 0;
            const auto [ptr, ec] =
                std::from_chars(digits.data(), digits.data() + digits.size(), uval);
            if (ec == std::errc{} && ptr == digits.data() + digits.size()) {
                cv = api.LLVMConstInt(type(ir), uval, 0);
            }
        }
    }
    if (!cv) {
        cv = api.LLVMConstIntOfString(type(ir), digits.c_str(), 10);
    }
    auto made = make(cv, literal);
    records.back().integer = true;
    return made;
}
Ref LlvmSink::floating(IrType ir, const std::string& bits) {
    return make(floating_value(ir, bits));
}
Ref LlvmSink::poison(IrType ir) {
    return make(api.LLVMGetPoison(type(ir)));
}
Ref LlvmSink::boolean(bool truth) {
    return make(api.LLVMConstInt(api.LLVMIntTypeInContext(context, 1), truth ? 1 : 0, 0), truth);
}
std::optional<bool> LlvmSink::known_bool(Ref operand) const {
    if (!operand) {
        internal("use of a null IR value");
    }
    return static_cast<const Record*>(operand.p)->literal;
}

Ref LlvmSink::load(IrType ir, Ref from) {
    return make(api.LLVMBuildLoad2(builder, type(ir), value(from), temporary_name()));
}
void LlvmSink::store(IrType, Ref stored, Ref dest) {
    api.LLVMBuildStore(builder, value(stored), value(dest));
}
Ref LlvmSink::null_pointer() {
    return make_address(api.LLVMConstNull(api.LLVMPointerTypeInContext(context, 0)));
}
Ref LlvmSink::load_access(IrType ir, Ref from, unsigned align, bool is_volatile) {
    auto* built = api.LLVMBuildLoad2(builder, type(ir), value(from), temporary_name());
    if (align != 0) {
        api.LLVMSetAlignment(built, align);
    }
    if (is_volatile) {
        api.LLVMSetVolatile(built, 1);
    }
    return make(built);
}
void LlvmSink::store_access(IrType, Ref stored, Ref dest, unsigned align, bool is_volatile) {
    auto* built = api.LLVMBuildStore(builder, value(stored), value(dest));
    if (align != 0) {
        api.LLVMSetAlignment(built, align);
    }
    if (is_volatile) {
        api.LLVMSetVolatile(built, 1);
    }
}
// The builders without a name parameter: the next temporary's name, as the others take it.
void LlvmSink::named(LLVMValueRef built) {
    const char* name = temporary_name();
    if (*name != 0) {
        api.LLVMSetValueName2(built, name, std::strlen(name));
    }
}
namespace {
LLVMAtomicOrdering llvm_order(AtomicOrder order) {
    switch (order) {
    case AtomicOrder::Monotonic:
        return LLVMAtomicOrderingMonotonic;
    case AtomicOrder::Acquire:
        return LLVMAtomicOrderingAcquire;
    case AtomicOrder::Release:
        return LLVMAtomicOrderingRelease;
    case AtomicOrder::AcqRel:
        return LLVMAtomicOrderingAcquireRelease;
    case AtomicOrder::SeqCst:
        break;
    }
    return LLVMAtomicOrderingSequentiallyConsistent;
}
LLVMAtomicRMWBinOp llvm_rmw(AtomicRmw op) {
    switch (op) {
    case AtomicRmw::Xchg:
        return LLVMAtomicRMWBinOpXchg;
    case AtomicRmw::Add:
        return LLVMAtomicRMWBinOpAdd;
    case AtomicRmw::Sub:
        return LLVMAtomicRMWBinOpSub;
    case AtomicRmw::And:
        return LLVMAtomicRMWBinOpAnd;
    case AtomicRmw::Nand:
        return LLVMAtomicRMWBinOpNand;
    case AtomicRmw::Or:
        return LLVMAtomicRMWBinOpOr;
    case AtomicRmw::Xor:
        return LLVMAtomicRMWBinOpXor;
    case AtomicRmw::Max:
        return LLVMAtomicRMWBinOpMax;
    case AtomicRmw::Min:
        return LLVMAtomicRMWBinOpMin;
    case AtomicRmw::UMax:
        return LLVMAtomicRMWBinOpUMax;
    case AtomicRmw::UMin:
        break;
    }
    return LLVMAtomicRMWBinOpUMin;
}
} // namespace
Ref LlvmSink::atomic_load(IrType ir, Ref from, unsigned align, AtomicOrder order) {
    auto* built = api.LLVMBuildLoad2(builder, type(ir), value(from), temporary_name());
    api.LLVMSetAlignment(built, align);
    api.LLVMSetOrdering(built, llvm_order(order));
    return make(built);
}
void LlvmSink::atomic_store(IrType, Ref stored, Ref dest, unsigned align, AtomicOrder order) {
    auto* built = api.LLVMBuildStore(builder, value(stored), value(dest));
    api.LLVMSetAlignment(built, align);
    api.LLVMSetOrdering(built, llvm_order(order));
}
Ref LlvmSink::atomic_rmw(AtomicRmw op, IrType, Ref dest, Ref operand, unsigned align,
                         AtomicOrder order) {
    auto* built = api.LLVMBuildAtomicRMW(builder, llvm_rmw(op), value(dest), value(operand),
                                         llvm_order(order), 0);
    api.LLVMSetAlignment(built, align);
    named(built);
    return make(built);
}
Ref LlvmSink::cmpxchg(IrType, Ref dest, Ref expected, Ref desired, unsigned align,
                      AtomicOrder success, AtomicOrder failure, bool weak) {
    auto* built = api.LLVMBuildAtomicCmpXchg(builder, value(dest), value(expected), value(desired),
                                             llvm_order(success), llvm_order(failure), 0);
    api.LLVMSetAlignment(built, align);
    if (weak) {
        api.LLVMSetWeak(built, 1);
    }
    named(built);
    return make(built);
}
void LlvmSink::fence(AtomicOrder order, bool single_thread) {
    api.LLVMBuildFence(builder, llvm_order(order), single_thread ? 1 : 0, "");
}
void LlvmSink::black_box_barrier(Ref pointer) {
    auto* void_type = api.LLVMVoidTypeInContext(context);
    if (!pointer) {
        auto* fn_type = api.LLVMFunctionType(void_type, nullptr, 0, 0);
        auto* asm_fn =
            api.LLVMGetInlineAsm(fn_type, "", 0, "~{memory}", 9, 1, 0, LLVMInlineAsmDialectATT, 0);
        api.LLVMBuildCall2(builder, fn_type, asm_fn, nullptr, 0, "");
        return;
    }
    auto* ptr_type = api.LLVMPointerTypeInContext(context, 0);
    auto* fn_type = api.LLVMFunctionType(void_type, &ptr_type, 1, 0);
    auto* asm_fn =
        api.LLVMGetInlineAsm(fn_type, "", 0, "r,~{memory}", 11, 1, 0, LLVMInlineAsmDialectATT, 0);
    auto* arg = value(pointer);
    api.LLVMBuildCall2(builder, fn_type, asm_fn, &arg, 1, "");
}
Ref LlvmSink::gep(IrType source, Ref base, const std::vector<std::pair<IrType, Ref>>& indices,
                  bool inbounds) {
    LLVMValueRef small_ops[8];
    std::vector<LLVMValueRef> heap_ops;
    LLVMValueRef* op_data = small_ops;
    if (indices.size() > std::size(small_ops)) {
        heap_ops.resize(indices.size());
        op_data = heap_ops.data();
    }
    bool constant_indices = true;
    for (size_t i = 0; i < indices.size(); ++i) {
        const auto* rec = static_cast<const Record*>(indices[i].second.p);
        op_data[i] = rec->value;
        constant_indices = constant_indices && rec->integer;
    }
    auto* built =
        inbounds ? api.LLVMBuildInBoundsGEP2(builder, type(source), value(base), op_data,
                                             static_cast<unsigned>(indices.size()), temporary_name())
                 : api.LLVMBuildGEP2(builder, type(source), value(base), op_data,
                                     static_cast<unsigned>(indices.size()), temporary_name());
    // TextSink's rule (a global or null base, or such a GEP; integer() indices), decided on what
    // each operand was made as: the IRBuilder also folds a GEP on a constant TextSink prints as
    // `%vN` (an extract of a constant aggregate), which stays a counted instruction there.
    const auto* from = static_cast<const Record*>(base.p);
    const bool constant_base = from->folded_gep || from->address;
    auto made = make(built);
    records.back().folded_gep = constant_base && constant_indices;
    return made;
}
bool LlvmSink::folded(Ref folded_value) const {
    if (!folded_value) {
        internal("use of a null IR value");
    }
    return static_cast<const Record*>(folded_value.p)->folded_gep;
}
Ref LlvmSink::icmp(lowering::Pred pred, IrType, Ref a, Ref b) {
    return make(api.LLVMBuildICmp(builder, predicate(pred), value(a), value(b), temporary_name()));
}
Ref LlvmSink::fcmp(lowering::FPred pred, IrType, Ref a, Ref b) {
    return make(api.LLVMBuildFCmp(builder, predicate(pred), value(a), value(b), temporary_name()));
}
Ref LlvmSink::select(IrType, Ref condition, Ref a, Ref b) {
    return make(
        api.LLVMBuildSelect(builder, value(condition), value(a), value(b), temporary_name()));
}
Ref LlvmSink::binary(lowering::BinOp op, IrType, Ref a, Ref b) {
    if (op == lowering::BinOp::ExactSDiv) {
        return make(api.LLVMBuildExactSDiv(builder, value(a), value(b), temporary_name()));
    }
    return make(api.LLVMBuildBinOp(builder, opcode(op), value(a), value(b), temporary_name()));
}
Ref LlvmSink::fneg(IrType, Ref a) {
    return make(api.LLVMBuildFNeg(builder, value(a), temporary_name()));
}
Ref LlvmSink::cast(lowering::CastOp op, IrType, Ref operand, IrType to) {
    return make(api.LLVMBuildCast(builder, opcode(op), value(operand), type(to), temporary_name()));
}
Ref LlvmSink::extract(IrType, Ref aggregate, size_t index) {
    return make(api.LLVMBuildExtractValue(builder, value(aggregate), static_cast<unsigned>(index),
                                          temporary_name()));
}
Ref LlvmSink::insert(IrType, Ref aggregate, IrType, Ref element, size_t index) {
    return make(api.LLVMBuildInsertValue(builder, value(aggregate), value(element),
                                         static_cast<unsigned>(index), temporary_name()));
}
Ref LlvmSink::extract_element(IrType, Ref vector, Ref index) {
    return make(
        api.LLVMBuildExtractElement(builder, value(vector), value(index), temporary_name()));
}
Ref LlvmSink::insert_element(IrType, Ref vector, Ref element, Ref index) {
    return make(api.LLVMBuildInsertElement(builder, value(vector), value(element), value(index),
                                           temporary_name()));
}
Ref LlvmSink::shuffle(IrType, Ref a, Ref b, IrType, const std::vector<uint32_t>& mask) {
    auto* i32 = api.LLVMInt32TypeInContext(context);
    std::vector<LLVMValueRef> lanes;
    lanes.reserve(mask.size());
    for (const auto index : mask) {
        lanes.push_back(api.LLVMConstInt(i32, index, 0));
    }
    auto* constant = api.LLVMConstVector(lanes.data(), static_cast<unsigned>(lanes.size()));
    return make(
        api.LLVMBuildShuffleVector(builder, value(a), value(b), constant, temporary_name()));
}
Ref LlvmSink::phi(IrType ir, const std::vector<std::pair<Ref, std::string>>& incoming) {
    auto* built = api.LLVMBuildPhi(builder, type(ir), temporary_name());
    std::vector<LLVMValueRef> values;
    std::vector<LLVMBasicBlockRef> blocks;
    values.reserve(incoming.size());
    blocks.reserve(incoming.size());
    for (const auto& [operand, from] : incoming) {
        values.push_back(value(operand));
        blocks.push_back(block(from));
    }
    api.LLVMAddIncoming(built, values.data(), blocks.data(), static_cast<unsigned>(values.size()));
    return make(built);
}
Ref LlvmSink::call(const lowering::Callee& callee, const std::vector<Ref>& arguments, Ref sret) {
    auto* target = function(callee);
    LLVMValueRef small_ops[16];
    std::vector<LLVMValueRef> heap_ops;
    const size_t total = arguments.size() + (callee.sret ? 1 : 0);
    LLVMValueRef* op_data = small_ops;
    if (total > std::size(small_ops)) {
        heap_ops.resize(total);
        op_data = heap_ops.data();
    }
    size_t idx = 0;
    if (callee.sret) {
        op_data[idx++] = value(sret);
    }
    for (auto argument : arguments) {
        op_data[idx++] = value(argument);
    }
    const bool none = callee.result->kind == IrTypeNode::Void;
    // A void call takes no name (W2) and, as in TextSink, no temporary number.
    auto* built =
        api.LLVMBuildCall2(builder, api.LLVMGlobalGetValueType(target), target, op_data,
                           static_cast<unsigned>(total), none ? "" : temporary_name());
    add_signature_attributes(nullptr, built, callee);
    if (none) {
        return {};
    }
    return make(built);
}

Ref LlvmSink::call_indirect(const lowering::Callee& callee, Ref target,
                            const std::vector<Ref>& arguments, Ref sret) {
    std::vector<LLVMTypeRef> params;
    params.reserve(callee.params.size() + 1);
    if (callee.sret) {
        params.push_back(api.LLVMPointerTypeInContext(context, 0));
    }
    const size_t count = callee.variadic ? callee.fixed : callee.params.size();
    for (size_t i = 0; i < count; ++i) {
        params.push_back(type(callee.params[i]));
    }
    auto* signature =
        api.LLVMFunctionType(type(callee.result), params.data(),
                             static_cast<unsigned>(params.size()), callee.variadic ? 1 : 0);
    std::vector<LLVMValueRef> operands;
    operands.reserve(arguments.size() + 1);
    if (callee.sret) {
        operands.push_back(value(sret));
    }
    for (auto argument : arguments) {
        operands.push_back(value(argument));
    }
    const bool none = callee.result->kind == IrTypeNode::Void;
    auto* built =
        api.LLVMBuildCall2(builder, signature, value(target), operands.data(),
                           static_cast<unsigned>(operands.size()), none ? "" : temporary_name());
    add_signature_attributes(nullptr, built, callee);
    if (none) {
        return {};
    }
    return make(built);
}
Ref LlvmSink::function_address(const lowering::Callee& callee) {
    return make_address(function(callee));
}
Ref LlvmSink::vtable(const std::string& name, bool comdat,
                     const std::vector<lowering::Callee>& slots,
                     const std::vector<uint64_t>& words) {
    auto* ptr = api.LLVMPointerTypeInContext(context, 0);
    std::vector<LLVMValueRef> entries;
    entries.reserve(slots.size() + words.size());
    for (const auto& slot : slots) {
        entries.push_back(slot.name.empty() ? api.LLVMConstNull(ptr) : function(slot));
    }
    auto* i64 = api.LLVMIntTypeInContext(context, 64);
    for (const auto word : words) {
        entries.push_back(api.LLVMConstIntToPtr(api.LLVMConstInt(i64, word, 0), ptr));
    }
    auto* table_type = api.LLVMArrayType2(ptr, entries.size());
    auto* variable = api.LLVMAddGlobal(module, table_type, name.c_str());
    api.LLVMSetInitializer(
        variable, entries.empty() ? api.LLVMConstNull(table_type)
                                  : api.LLVMConstArray2(ptr, entries.data(), entries.size()));
    api.LLVMSetGlobalConstant(variable, 1);
    if (comdat) {
        api.LLVMSetLinkage(variable, LLVMLinkOnceODRLinkage);
        api.LLVMSetVisibility(variable, LLVMHiddenVisibility);
        if (comdats) {
            api.LLVMSetComdat(variable, api.LLVMGetOrInsertComdat(module, name.c_str()));
        }
    } else {
        api.LLVMSetLinkage(variable, LLVMInternalLinkage);
    }
    return make_address(variable);
}
void LlvmSink::br(const std::string& target) {
    api.LLVMBuildBr(builder, block(target));
}
void LlvmSink::cond_br(Ref condition, const std::string& yes, const std::string& no) {
    api.LLVMBuildCondBr(builder, value(condition), block(yes), block(no));
}
void LlvmSink::cond_br_weighted(Ref condition, const std::string& yes, const std::string& no,
                                uint32_t yes_weight, uint32_t no_weight) {
    auto* branch = api.LLVMBuildCondBr(builder, value(condition), block(yes), block(no));
    auto& md_value = branch_weights[{yes_weight, no_weight}];
    if (!md_value) {
        if (prof_kind == 0) {
            prof_kind = api.LLVMGetMDKindIDInContext(context, "prof", 4);
        }
        auto* i32 = api.LLVMIntTypeInContext(context, 32);
        auto* tag = api.LLVMMDStringInContext2(context, "branch_weights", 14);
        auto* tw = api.LLVMValueAsMetadata(api.LLVMConstInt(i32, yes_weight, 0));
        auto* fw = api.LLVMValueAsMetadata(api.LLVMConstInt(i32, no_weight, 0));
        LLVMMetadataRef operands[] = {tag, tw, fw};
        md_value = api.LLVMMetadataAsValue(context, api.LLVMMDNodeInContext2(context, operands, 3));
    }
    api.LLVMSetMetadata(branch, prof_kind, md_value);
}
void LlvmSink::switch_(IrType, Ref operand, const std::string& otherwise,
                       const std::vector<std::pair<Ref, std::string>>& cases) {
    auto* built = api.LLVMBuildSwitch(builder, value(operand), block(otherwise),
                                      static_cast<unsigned>(cases.size()));
    for (const auto& [match, target] : cases) {
        api.LLVMAddCase(built, value(match), block(target));
    }
}
void LlvmSink::ret(IrType, Ref returned) {
    api.LLVMBuildRet(builder, value(returned));
}
void LlvmSink::ret_void() {
    api.LLVMBuildRetVoid(builder);
}
void LlvmSink::unreachable() {
    api.LLVMBuildUnreachable(builder);
}

LLVMModuleRef lower_to_llvm(const Program& program, const Partition& partition, size_t cgu,
                            const LoweringOptions& options, LLVMContextRef context, bool keep_names,
                            lowering::IrCounts* counts) {
    lowering::IrTypes types;
    LlvmSink sink(llvm_api(), context, "crux", *program.target, keep_names);
    sink.enable_debug(options.debug);
    const auto emitted = lowering::lower(program, partition, cgu, options, types, sink);
    if (counts) {
        *counts = emitted;
    }
    // H1.5 (D81): `sanitize_address` (the `asan` pass instruments only functions carrying it)
    // comes from lowering (ModuleBuilder::every_function), as in the TextSink.
    return sink.take();
}
} // namespace crux
