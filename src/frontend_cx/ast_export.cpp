// The C++ AST -> arena Writer (ast_schema.hpp): the round-trip half of the P3.2 proof
// (CRUX_INTERNAL_AST_ROUNDTRIP=1 exports each C++ parse and imports it back) and the concrete
// form of the ast.cx encoding the Crux parser writes.
#include "frontend_cx/ast_schema.hpp"

#include <cstring>
#include <string_view>
#include <unordered_map>

namespace crux::frontend_cx::ast {
namespace {
bool same_traits(const TypeTraits& a, const TypeTraits& b) {
    return a.copyable == b.copyable && a.cleanup == b.cleanup && a.destructor == b.destructor &&
           a.enumeration == b.enumeration && a.results == b.results &&
           a.parametric == b.parametric && a.never_drops == b.never_drops &&
           a.interior_root == b.interior_root && a.interior == b.interior &&
           a.borrows == b.borrows && a.mutable_borrows == b.mutable_borrows &&
           a.loan_drop == b.loan_drop && a.linear_root == b.linear_root && a.linear == b.linear &&
           a.released_linear == b.released_linear;
}
// The replayed Type equals the exported one (the parts the direct tags do not set).
bool same_type(const Type& a, const Type& b) {
    const auto same_part = [](const std::shared_ptr<const Type>& x,
                              const std::shared_ptr<const Type>& y) {
        return !x == !y && (!x || same_type(*x, *y));
    };
    if (a.form != b.form || a.name.str() != b.name.str() || a.length != b.length ||
        a.length_text != b.length_text || !same_part(a.element, b.element) ||
        !same_part(a.error, b.error) || !a.traits != !b.traits ||
        (a.traits && !same_traits(*a.traits, *b.traits)) || !a.params != !b.params) {
        return false;
    }
    if (a.params) {
        if (a.params->size() != b.params->size()) {
            return false;
        }
        for (size_t i = 0; i < a.params->size(); ++i) {
            if (!same_type((*a.params)[i], (*b.params)[i])) {
                return false;
            }
        }
    }
    return true;
}

class Writer {
  public:
    explicit Writer(Arena& out) : a(out) {}

    template <class X> uint32_t node(X& x) {
        const uint32_t id = begin(KindOf<std::remove_const_t<X>>::value);
        if constexpr (std::is_same_v<std::remove_const_t<X>, Expr> ||
                      std::is_same_v<std::remove_const_t<X>, Stmt> ||
                      std::is_same_v<std::remove_const_t<X>, MatchArm>) {
            ids.emplace(static_cast<const void*>(&x), id);
        }
        schema(*this, const_cast<std::remove_const_t<X>&>(x));
        return end();
    }
    void put(uint32_t tag, uint64_t value) {
        if (value > UINT32_MAX) {
            throw Unencodable("a value past u32 for tag " + std::to_string(tag));
        }
        frames.back().pairs.push_back(tag);
        frames.back().pairs.push_back(static_cast<uint32_t>(value));
    }

    // Visitor (ast_schema.hpp).
    void span(Span& s) {
        const uint32_t id = frames.back().id;
        a.starts[id] = offset(s.start);
        a.ends[id] = offset(s.end);
    }
    void text(std::string& s) {
        a.texts[frames.back().id] = intern(s);
    }
    void text(InternedString& s) {
        a.texts[frames.back().id] = intern(s.str());
    }
    template <class K> void kind(K& k) {
        a.subs[frames.back().id] = static_cast<uint8_t>(k);
    }
    void str(uint32_t tag, std::string& s) {
        if (!s.empty()) {
            put(tag, intern(s));
        }
    }
    void str(uint32_t tag, CompactString& s) {
        if (!s.empty()) {
            put(tag, intern(s.str()));
        }
    }
    void opt_str(uint32_t tag, std::optional<std::string>& s) {
        if (s) {
            put(tag, intern(*s));
        }
    }
    void flag(uint32_t tag, bool& b) {
        if (b) {
            put(tag, 1);
        }
    }
    template <class T> void num(uint32_t tag, T& x, T fallback) {
        if (x != fallback) {
            put(tag, small(static_cast<int64_t>(x)));
        }
    }
    template <class T> void wide(uint32_t tag, uint32_t hi, T& x, T fallback) {
        if (x != fallback) {
            put_wide(tag, hi, static_cast<uint64_t>(x));
        }
    }
    template <class T> void opt_wide(uint32_t tag, uint32_t hi, std::optional<T>& x) {
        if (x) {
            put_wide(tag, hi, static_cast<uint64_t>(*x));
        }
    }
    void strs(uint32_t tag, std::vector<std::string>& values) {
        for (const auto& s : values) {
            put(tag, intern(s));
        }
    }
    template <class T> void nums(uint32_t tag, std::vector<T>& values) {
        for (const auto x : values) {
            if constexpr (std::is_signed_v<T>) {
                put(tag, small(static_cast<int64_t>(x)));
            } else {
                put(tag, static_cast<uint64_t>(x));
            }
        }
    }
    void bools(uint32_t tag, std::vector<bool>& values) {
        for (const bool b : values) {
            put(tag, b ? 1 : 0);
        }
    }
    void span_field(uint32_t tag, uint32_t end_tag, Span& s) {
        if (s.start != 0 || s.end != 0) {
            put(tag, offset(s.start));
            put(end_tag, offset(s.end));
        }
    }
    void spans(uint32_t tag, uint32_t end_tag, std::vector<Span>& values) {
        for (const auto& s : values) {
            put(tag, offset(s.start));
            put(end_tag, offset(s.end));
        }
    }
    void type(uint32_t tag, Type& t) {
        if (!plain_type(t)) {
            put(tag, type_node(t));
        }
    }
    void type(uint32_t tag, CompactType& t) {
        if (t.present() && !plain_type(t.get())) {
            put(tag, type_node(t.get()));
        }
    }
    void opt_type(uint32_t tag, std::optional<Type>& t) {
        if (t) {
            put(tag, type_node(*t));
        }
    }
    void opt_type(uint32_t tag, OptionalType& t) {
        if (t) {
            put(tag, type_node(*t));
        }
    }
    void types(uint32_t tag, std::vector<Type>& values) {
        for (const auto& t : values) {
            put(tag, type_node(t));
        }
    }
    void type_rows(uint32_t tag, std::vector<std::vector<Type>>& rows) {
        for (const auto& row : rows) {
            begin(k_list);
            for (const auto& t : row) {
                put(CxfTag_item, type_node(t));
            }
            put(tag, end());
        }
    }
    void type_args(uint32_t tag, std::shared_ptr<const TypeArguments>& args) {
        if (args) {
            put(tag, args_node(*args));
        }
    }
    void type_args_list(uint32_t tag, std::vector<std::shared_ptr<const TypeArguments>>& list) {
        for (const auto& args : list) {
            put(tag, args ? args_node(*args) : 0);
        }
    }
    void expr(uint32_t tag, E& e) {
        if (e) {
            put(tag, node(*e));
        }
    }
    void shared_expr(uint32_t tag, std::shared_ptr<const Expr>& e) {
        if (e) {
            put(tag, shared(*e));
        }
    }
    void exprs(uint32_t tag, std::vector<E>& values) {
        for (const auto& e : values) {
            put(tag, e ? node(*e) : 0);
        }
    }
    void stmt(uint32_t tag, S& s) {
        if (s) {
            put(tag, node(*s));
        }
    }
    void stmts(uint32_t tag, std::vector<S>& values) {
        for (const auto& s : values) {
            put(tag, s ? node(*s) : 0);
        }
    }
    void arms(uint32_t tag, std::vector<AstPtr<MatchArm>>& values) {
        for (const auto& arm : values) {
            put(tag, arm ? node(*arm) : 0);
        }
    }
    template <class X> void nodes(uint32_t tag, std::vector<X>& values) {
        for (auto& x : values) {
            put(tag, node(x));
        }
    }
    template <class X> void shared_node(uint32_t tag, std::shared_ptr<const X>& x) {
        if (x) {
            put(tag, shared(*x));
        }
    }
    template <class X> void shared_node(uint32_t tag, std::shared_ptr<X>& x) {
        if (x) {
            put(tag, node(*x));
        }
    }
    void pattern(uint32_t tag, std::shared_ptr<MatchPattern>& p) {
        if (p) {
            put(tag, node(*p));
        }
    }
    void patterns(uint32_t tag, std::vector<std::shared_ptr<MatchPattern>>& values) {
        for (const auto& p : values) {
            if (!p) {
                throw Unencodable("a null payload pattern");
            }
            put(tag, node(*p));
        }
    }
    template <class X> void ref(uint32_t tag, X*& pointer) {
        if (pointer) {
            const auto found = ids.find(pointer);
            if (found == ids.end()) {
                throw Unencodable("a Module pointer outside the tree");
            }
            put(tag, found->second);
        }
    }
    void unencoded(bool is_default, const char* what) {
        if (!is_default) {
            throw Unencodable(std::string(what) + " is set");
        }
    }

    uint32_t begin(Kind kind) {
        const auto id = static_cast<uint32_t>(a.kinds.size());
        if (a.kinds.size() >= UINT32_MAX) {
            throw Unencodable("more than 2^32 nodes");
        }
        a.kinds.push_back(kind);
        a.subs.push_back(0);
        a.starts.push_back(0);
        a.ends.push_back(0);
        a.texts.push_back(0);
        a.firsts.push_back(0);
        a.lens.push_back(0);
        frames.push_back({id, {}});
        return id;
    }
    uint32_t end() {
        auto frame = std::move(frames.back());
        frames.pop_back();
        a.firsts[frame.id] = offset(a.extra.size());
        a.lens[frame.id] = offset(frame.pairs.size() / 2);
        a.extra.insert(a.extra.end(), frame.pairs.begin(), frame.pairs.end());
        return frame.id;
    }

  private:
    struct Frame {
        uint32_t id;
        std::vector<uint32_t> pairs;
    };
    Arena& a;
    std::vector<Frame> frames;
    std::unordered_map<const void*, uint32_t> ids, shared_ids;
    std::unordered_map<std::string, uint32_t> strings;

    static uint32_t offset(size_t value) {
        if (value > UINT32_MAX) {
            throw Unencodable("an offset past u32");
        }
        return static_cast<uint32_t>(value);
    }
    static uint32_t small(int64_t value) {
        if (value < INT32_MIN || value > UINT32_MAX) {
            throw Unencodable("a small number past 32 bits");
        }
        return static_cast<uint32_t>(value);
    }
    void put_wide(uint32_t tag, uint32_t hi, uint64_t value) {
        put(tag, value & UINT32_MAX);
        if (value >> 32) {
            put(hi, value >> 32);
        }
    }
    uint32_t intern(const std::string& s) {
        if (s.empty()) {
            return 0;
        }
        const auto found = strings.find(s);
        if (found != strings.end()) {
            return found->second;
        }
        a.strings += s;
        a.string_ends.push_back(offset(a.strings.size()));
        const auto id = static_cast<uint32_t>(a.string_ends.size());
        strings.emplace(s, id);
        return id;
    }
    template <class X> uint32_t shared(const X& x) {
        const auto found = shared_ids.find(&x);
        if (found != shared_ids.end()) {
            return found->second;
        }
        const uint32_t id = node(x);
        shared_ids.emplace(&x, id);
        return id;
    }
    uint32_t args_node(const TypeArguments& args) {
        begin(k_list);
        for (const auto& arg : args) {
            put(CxfTag_item, node(arg));
        }
        return end();
    }
    uint32_t type_node(const Type& t) {
        const uint32_t id = begin(k_type);
        TypeParts parts;
        switch (t.form) {
        case Type::FnPointer:
            parts.recipe = ty_fn_pointer;
            parts.c_abi = t.c_fn_pointer();
            parts.variadic = t.c_variadic();
            parts.abi = t.fn_abi();
            break;
        case Type::Interface:
            parts.recipe = t.params ? ty_fn_interface : ty_named;
            break;
        case Type::Optional:
        case Type::SharedReference:
        case Type::MutableReference:
        case Type::Owner:
        case Type::Pointer:
        case Type::ConstPointer:
            parts.recipe = ty_compose;
            break;
        case Type::Array:
            parts.recipe = ty_array;
            break;
        case Type::Result:
            parts.recipe = ty_result;
            break;
        case Type::Tuple:
            parts.recipe = ty_tuple;
            break;
        default:
            parts.recipe = ty_named;
            break;
        }
        a.subs[id] = parts.recipe;
        const auto part = [&](uint32_t tag, const std::shared_ptr<const Type>& p) {
            if (!p) {
                throw Unencodable("Type " + t.name.str() + " without a required part");
            }
            put(tag, type_node(*p));
            return *p;
        };
        switch (parts.recipe) {
        case ty_named:
            parts.text = t.name.str();
            a.texts[id] = intern(parts.text);
            break;
        case ty_compose:
            parts.form = t.form;
            put(CxfTag_form, static_cast<uint32_t>(t.form));
            parts.element = part(CxfTag_element, t.element);
            break;
        case ty_array:
            parts.element = part(CxfTag_element, t.element);
            parts.length = t.length;
            put_wide(CxfTag_length, CxfTag_length_hi, t.length);
            parts.length_text = t.length_text;
            if (!t.length_text.empty()) {
                put(CxfTag_length_text, intern(t.length_text));
            }
            break;
        case ty_result:
            parts.element = part(CxfTag_element, t.element);
            parts.error = part(CxfTag_error, t.error);
            break;
        case ty_fn_pointer:
        case ty_fn_interface:
            if (!t.params) {
                throw Unencodable("fn Type " + t.name.str() + " without params");
            }
            for (const auto& p : *t.params) {
                put(CxfTag_params, type_node(p));
                parts.params.push_back(p);
            }
            parts.element = part(CxfTag_element, t.element);
            if (parts.recipe == ty_fn_interface) {
                const std::string spelled = t.name.str();
                parts.text = spelled.substr(0, spelled.find('('));
                a.texts[id] = intern(parts.text);
            } else {
                if (parts.c_abi) {
                    put(CxfTag_c_abi, 1);
                }
                if (parts.variadic) {
                    put(CxfTag_variadic, 1);
                }
                if (parts.abi != Abi::C) {
                    put(CxfTag_abi, static_cast<uint32_t>(parts.abi));
                }
            }
            break;
        case ty_tuple:
            if (!t.params) {
                throw Unencodable("tuple Type " + t.name.str() + " without elements");
            }
            for (const auto& p : *t.params) {
                put(CxfTag_params, type_node(p));
                parts.params.push_back(p);
            }
            break;
        }
        // Direct fields after the constructor.
        auto args = t.args;
        type_args(CxfTag_args, args);
        if (t.self_spelled) {
            put(CxfTag_self_spelled, 1);
        }
        if (!t.spelling.empty()) {
            put(CxfTag_spelling, intern(t.spelling));
        }
        auto length_expr = t.length_expr;
        shared_expr(CxfTag_length_expr, length_expr);
        const bool named = parts.recipe == ty_named;
        if (named && t.form != Type::Named) {
            put(CxfTag_form, static_cast<uint32_t>(t.form));
        }
        auto replayed = replay_type(std::move(parts));
        if (!replayed) {
            throw Unencodable("Type " + t.name.str() + " has no replay");
        }
        if (named) {
            replayed->form = t.form;
        }
        if (!same_type(*replayed, t)) {
            throw Unencodable("Type " + t.name.str() + " does not replay exactly");
        }
        return end();
    }
};
} // namespace

std::optional<Type> replay_type(TypeParts parts) {
    switch (parts.recipe) {
    case ty_named:
        return Type{TypeName(std::move(parts.text))};
    case ty_compose:
        if (!parts.element ||
            (parts.form != Type::Optional && parts.form != Type::SharedReference &&
             parts.form != Type::MutableReference && parts.form != Type::Owner &&
             parts.form != Type::Pointer && parts.form != Type::ConstPointer)) {
            return std::nullopt;
        }
        return Type::compose(parts.form, std::move(*parts.element));
    case ty_array:
        if (!parts.element) {
            return std::nullopt;
        }
        return Type::array(std::move(*parts.element), parts.length, std::move(parts.length_text));
    case ty_result:
        if (!parts.element || !parts.error) {
            return std::nullopt;
        }
        return Type::result(std::move(*parts.element), std::move(*parts.error));
    case ty_fn_pointer:
        if (!parts.element) {
            return std::nullopt;
        }
        return Type::function_pointer(std::move(parts.params), std::move(*parts.element),
                                      parts.c_abi, parts.variadic, parts.abi);
    case ty_fn_interface:
        if (!parts.element) {
            return std::nullopt;
        }
        return Type::fn_interface_type(parts.text, std::move(parts.params),
                                       std::move(*parts.element));
    case ty_tuple:
        if (parts.params.size() < 2) {
            return std::nullopt;
        }
        return Type::tuple(std::move(parts.params));
    }
    return std::nullopt;
}

CxfAst Arena::view() const {
    CxfAst v{};
    v.node_count = static_cast<uint32_t>(kinds.size());
    v.kinds = kinds.data();
    v.subs = subs.data();
    v.starts = starts.data();
    v.ends = ends.data();
    v.texts = texts.data();
    v.firsts = firsts.data();
    v.lens = lens.data();
    v.extra_len = static_cast<uint32_t>(extra.size());
    v.extra = extra.data();
    v.string_count = static_cast<uint32_t>(string_ends.size());
    v.strings = reinterpret_cast<const uint8_t*>(strings.data());
    v.string_ends = string_ends.data();
    v.root = root;
    v.diag_count = diag_count;
    v.diag_words = static_cast<uint32_t>(diags.size());
    v.diags = diags.data();
    v.diag_bytes_len = static_cast<uint32_t>(diag_bytes.size());
    v.diag_bytes = reinterpret_cast<const uint8_t*>(diag_bytes.data());
    return v;
}

void export_module(const Module& m, bool text_literals, bool c_text_literals, Arena& out) {
    Writer w(out);
    const uint32_t id = w.begin(k_module);
    schema(w, const_cast<Module&>(m));
    if (text_literals) {
        w.put(CxfTag_text_literals, 1);
    }
    if (c_text_literals) {
        w.put(CxfTag_c_text_literals, 1);
    }
    w.end();
    out.root = id;
}

void export_lazy_body(const Stmt& body, Arena& out) {
    Writer w(out);
    out.root = w.node(body);
}

void export_diagnostics(const std::vector<Diagnostic>& diagnostics, Arena& out) {
    const auto offset = [](size_t value) {
        if (value > UINT32_MAX) {
            throw Unencodable("a diagnostic offset past u32");
        }
        return static_cast<uint32_t>(value);
    };
    const auto text = [&](const std::string& s) {
        out.diags.push_back(offset(out.diag_bytes.size()));
        out.diag_bytes += s;
        out.diags.push_back(offset(out.diag_bytes.size()));
    };
    for (const auto& d : diagnostics) {
        if (d.code.size() != 5 || d.code[0] != 'E' ||
            d.code.find_first_not_of("0123456789", 1) != std::string::npos || d.fix) {
            throw Unencodable("diagnostic " + d.code + " has no arena form");
        }
        out.diags.push_back(static_cast<uint32_t>(std::stoul(d.code.substr(1))));
        text(d.message);
        out.diags.push_back(offset(d.span.start));
        out.diags.push_back(offset(d.span.end));
        out.diags.push_back(offset(d.related.size()));
        for (const auto& [location, note] : d.related) {
            out.diags.push_back(offset(location.bytes.start));
            out.diags.push_back(offset(location.bytes.end));
            text(note);
        }
        ++out.diag_count;
    }
}
} // namespace crux::frontend_cx::ast
