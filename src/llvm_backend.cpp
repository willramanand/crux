#include "coval.hpp"

#include <cmath>
#include <iomanip>
#include <limits>

namespace coval {
namespace {
std::string number(Wide n) {
    if (n == 0) {
        return "0";
    }
    bool negative = n < 0;
    if (negative) {
        n = -n;
    }
    std::string out;
    while (n) {
        out += static_cast<char>('0' + n % 10);
        n /= 10;
    }
    if (negative) {
        out += '-';
    }
    std::reverse(out.begin(), out.end());
    return out;
}
std::string ty(const Type& t) {
    if (t.form == Type::Result) {
        auto value = t.element->name == "void" ? std::string{} : ty(*t.element);
        return "{ i32, {" + value + "}, {" + ty(*t.error) + "} }";
    }
    if (t.slice()) {
        return "{ ptr, i64 }";
    }
    if (t.reference() || t.form == Type::Owner) {
        return "ptr";
    }
    if (t.form == Type::Array) {
        return "[" + std::to_string(t.length) + " x " + ty(*t.element) + "]";
    }
    if (t.form == Type::Optional) {
        return "{ i1, " + ty(*t.element) + " }";
    }
    if (t.form != Type::Named) {
        throw std::logic_error("internal error: unsupported type reached LLVM lowering");
    }
    return t.name == "void"  ? "void"
           : t.name == "f32" ? "float"
           : t.name == "f64" ? "double"
           : t.bits()        ? "i" + std::to_string(t.bits())
                             : "%coval_user_" + t.name;
}
std::string slot(int id) {
    return "%s" + std::to_string(id);
}
std::string llvm_bytes(const std::string& bytes) {
    std::ostringstream out;
    for (char raw : bytes) {
        out << '\\' << std::hex << std::setw(2) << std::setfill('0')
            << static_cast<unsigned>(static_cast<unsigned char>(raw));
    }
    out << "\\00";
    return out.str();
}
class Backend {
    Source* source = nullptr;
    const Program& program;
    Type current_result;
    bool trace_resources;
    std::string source_global;
    std::ostringstream globals, declarations, code;
    std::set<std::string> intrinsics;
    int temporary = 0, label_id = 0, message_id = 0;
    bool ended = false;
    std::string current;
    std::vector<std::pair<std::string, std::string>> loops;
    struct ResourceSlot {
        std::string pointer, flag;
        Type type;
    };
    struct CleanupAction {
        ResourceSlot resource;
        const Stmt* deferred = nullptr;
        CleanupAction(ResourceSlot resource) : resource(std::move(resource)) {}
        explicit CleanupAction(const Stmt* deferred) : deferred(deferred) {}
    };
    struct DeferredSlot {
        std::string flag;
        std::vector<std::string> arguments;
    };
    std::vector<std::vector<CleanupAction>> scopes;
    std::map<const Stmt*, DeferredSlot> deferred_calls;
    struct MatchSlot {
        std::string pointer, flag;
        std::vector<std::vector<std::string>> fields;
    };
    std::map<const Expr*, MatchSlot> matches;
    std::vector<size_t> loop_scopes;
    std::map<const Expr*, ResourceSlot> owned_temporaries;
    std::vector<ResourceSlot> pending_temporaries;
    std::map<std::string, std::string> drop_names, type_labels;
    std::vector<Type> drop_types;
    int owned_temporary_id = 0;
    static std::string live(int symbol) {
        return "%live" + std::to_string(symbol);
    }
    ResourceSlot local_resource(int symbol, const Type& type) {
        return {slot(symbol), live(symbol), type};
    }
    std::string type_label(const Type& type) {
        auto found = type_labels.find(type.name);
        if (found != type_labels.end()) {
            return found->second;
        }
        auto name = "@.resource_type." + std::to_string(type_labels.size());
        type_labels[type.name] = name;
        globals << name << " = private unnamed_addr constant [" << type.name.size() + 1
                << " x i8] c\"" << llvm_bytes(type.name) << "\"\n";
        return name;
    }
    std::string drop_name(const Type& type) {
        auto found = drop_names.find(type.name);
        if (found != drop_names.end()) {
            return found->second;
        }
        auto name = "coval_user_drop_" + std::to_string(drop_types.size());
        drop_names[type.name] = name;
        drop_types.push_back(type);
        return name;
    }
    void drop_at(const Type& type, const std::string& pointer) {
        if (type.needs_cleanup()) {
            line("call void @" + drop_name(type) + "(ptr " + pointer + ")");
        }
    }
    void guarded_drop(const ResourceSlot& resource) {
        auto active = instruction("load i1, ptr " + resource.flag);
        auto yes = label(), end = label();
        line("br i1 " + active + ", label %" + yes + ", label %" + end);
        begin(yes);
        line("store i1 false, ptr " + resource.flag);
        drop_at(resource.type, resource.pointer);
        jump(end);
        begin(end);
    }
    void cleanup_from(size_t depth) {
        for (size_t i = scopes.size(); i > depth; --i) {
            for (auto action = scopes[i - 1].rbegin(); action != scopes[i - 1].rend(); ++action) {
                if (action->deferred) {
                    cleanup_deferred(*action->deferred);
                } else {
                    guarded_drop(action->resource);
                }
            }
        }
    }
    void cleanup_deferred(const Stmt& st) {
        const auto& deferred = deferred_calls.at(&st);
        const auto& call = *st.expr;
        auto active = instruction("load i1, ptr " + deferred.flag);
        auto yes = label(), end = label();
        line("br i1 " + active + ", label %" + yes + ", label %" + end);
        begin(yes);
        line("store i1 false, ptr " + deferred.flag);
        std::string arguments;
        for (size_t i = 0; i < call.args.size(); ++i) {
            auto value =
                instruction("load " + ty(call.args[i]->type) + ", ptr " + deferred.arguments[i]);
            if (i) {
                arguments += ", ";
            }
            arguments += ty(call.args[i]->type);
            arguments += ' ';
            arguments += value;
        }
        auto operation = "call " + ty(call.type) + " @" + call.link_name + "(" + arguments + ")";
        if (call.type.name == "void") {
            line(operation);
        } else {
            auto result = instruction(operation);
            if (call.type.needs_cleanup()) {
                const auto& resource = owned_temporaries.at(&call);
                line("store " + ty(call.type) + " " + result + ", ptr " + resource.pointer);
                drop_at(call.type, resource.pointer);
            }
        }
        jump(end);
        begin(end);
    }
    void flush_temporaries() {
        for (auto action = pending_temporaries.rbegin(); action != pending_temporaries.rend();
             ++action) {
            guarded_drop(*action);
        }
        pending_temporaries.clear();
    }
    void consume(const Expr& e) {
        if (!e.type.needs_cleanup()) {
            return;
        }
        if (e.kind == Expr::Temporary) {
            line("store i1 false, ptr " + live(e.symbol));
        } else {
            auto found = owned_temporaries.find(&e);
            if (found == owned_temporaries.end()) {
                throw std::logic_error("internal error: unchecked resource copy reached lowering");
            }
            line("store i1 false, ptr " + found->second.flag);
        }
    }
    std::string temp() {
        return "%v" + std::to_string(temporary++);
    }
    std::string label() {
        return "b" + std::to_string(label_id++);
    }
    void line(const std::string& text) {
        code << "  " << text << '\n';
    }
    void begin(const std::string& name) {
        code << name << ":\n";
        current = name;
        ended = false;
    }
    void jump(const std::string& target) {
        if (!ended) {
            line("br label %" + target);
            ended = true;
        }
    }
    std::string instruction(const std::string& text) {
        auto v = temp();
        line(v + " = " + text);
        return v;
    }
    std::string address(const Expr& e) {
        switch (e.kind) {
        case Expr::Name:
            return e.link_name.empty() ? slot(e.symbol) : '@' + e.link_name;
        case Expr::Dereference:
            return expression(*e.args[0]);
        case Expr::Member: {
            auto base = address(*e.args[0]);
            return instruction("getelementptr " + ty(e.args[0]->type) + ", ptr " + base +
                               ", i32 0, i32 " + std::to_string(e.field_indices[0]));
        }
        case Expr::Index: {
            auto [pointer, length] = array_storage(*e.args[0]);
            auto index = expression(*e.args[1]);
            auto outside = instruction("icmp uge i64 " + index + ", " + length);
            guard(outside, "P0006", e.span);
            if (e.args[0]->type.length == Type::unsized) {
                return instruction("getelementptr inbounds " + ty(e.type) + ", ptr " + pointer +
                                   ", i64 " + index);
            }
            return instruction("getelementptr inbounds " + ty(e.args[0]->type) + ", ptr " +
                               pointer + ", i64 0, i64 " + index);
        }
        case Expr::Temporary: {
            auto value = expression(*e.args[0]);
            line("store " + ty(e.type) + " " + value + ", ptr " + slot(e.symbol));
            consume(*e.args[0]);
            if (e.type.needs_cleanup()) {
                line("store i1 true, ptr " + live(e.symbol));
                pending_temporaries.push_back(local_resource(e.symbol, e.type));
            }
            return slot(e.symbol);
        }
        default:
            throw std::logic_error("internal error: non-place address requested");
        }
    }
    // Base pointer and element count of an array place or of a slice's referent.
    std::pair<std::string, std::string> array_storage(const Expr& base) {
        if (base.type.length == Type::unsized) {
            if (base.kind != Expr::Dereference) {
                throw std::logic_error("internal error: unsized array without a slice view");
            }
            auto view = expression(*base.args[0]);
            return {instruction("extractvalue { ptr, i64 } " + view + ", 0"),
                    instruction("extractvalue { ptr, i64 } " + view + ", 1")};
        }
        return {address(base), std::to_string(base.type.length)};
    }
    void guard(const std::string& failure, const std::string& category, Span span) {
        auto fail = label(), ok = label();
        auto [ln, col] = source->position(span.start);
        std::string message = category + ": runtime safety check failed",
                    name = "@.msg" + std::to_string(message_id++);
        globals << name << " = private unnamed_addr constant [" << message.size() + 1
                << " x i8] c\"" << llvm_bytes(message) << "\"\n";
        line("br i1 " + failure + ", label %" + fail + ", label %" + ok);
        begin(fail);
        line("call void @coval_panic(ptr " + name + ", ptr " + source_global + ", i32 " +
             std::to_string(ln) + ", i32 " + std::to_string(col) + ")");
        line("unreachable");
        begin(ok);
    }
    std::string cast(const std::string& value, const Type& from, const Type& to, Span span) {
        if (from == to) {
            return value;
        }
        if (from.integer() && to.floating()) {
            return instruction(std::string(from.signed_int() ? "sitofp " : "uitofp ") + ty(from) +
                               " " + value + " to " + ty(to));
        }
        if (from.floating() && to.integer()) {
            auto low = instruction("fcmp olt " + ty(from) + " " + value + ", " +
                                   floating_bits(static_cast<double>(minimum(to))));
            int precision = from.name == "f32" ? 24 : 53,
                value_bits = to.bits() - (to.signed_int() ? 1 : 0);
            bool exclusive = value_bits > precision;
            double upper =
                exclusive ? std::ldexp(1.0, value_bits) : static_cast<double>(maximum(to));
            auto high = instruction(std::string(exclusive ? "fcmp oge " : "fcmp ogt ") + ty(from) +
                                    " " + value + ", " + floating_bits(upper));
            auto nan = instruction("fcmp uno " + ty(from) + " " + value + ", " + value);
            auto range = instruction("or i1 " + low + ", " + high);
            auto invalid = instruction("or i1 " + nan + ", " + range);
            guard(invalid, "P0004", span);
            return instruction(std::string(to.signed_int() ? "fptosi " : "fptoui ") + ty(from) +
                               " " + value + " to " + ty(to));
        }
        if (from.floating() && to.floating()) {
            if (to.name == "f32") {
                auto lower = instruction("fcmp olt double " + value + ", " +
                                         floating_bits(-std::numeric_limits<float>::max()));
                auto upper = instruction("fcmp ogt double " + value + ", " +
                                         floating_bits(std::numeric_limits<float>::max()));
                auto beyond = instruction("or i1 " + lower + ", " + upper);
                auto pos_inf = instruction("fcmp oeq double " + value + ", " +
                                           floating_bits(std::numeric_limits<double>::infinity()));
                auto neg_inf = instruction("fcmp oeq double " + value + ", " +
                                           floating_bits(-std::numeric_limits<double>::infinity()));
                auto infinite = instruction("or i1 " + pos_inf + ", " + neg_inf);
                auto finite = instruction("xor i1 " + infinite + ", true");
                auto invalid = instruction("and i1 " + beyond + ", " + finite);
                guard(invalid, "P0004", span);
            }
            return instruction(std::string(from.bits() > to.bits() ? "fptrunc " : "fpext ") +
                               ty(from) + " " + value + " to " + ty(to));
        }
        // Compare in i128 before truncation or sign change, so checks cannot themselves overflow.
        if (minimum(to) > minimum(from) || maximum(to) < maximum(from)) {
            auto wide = instruction(std::string(from.signed_int() ? "sext " : "zext ") + ty(from) +
                                    " " + value + " to i128");
            auto low = instruction("icmp slt i128 " + wide + ", " + number(minimum(to)));
            auto high = instruction("icmp sgt i128 " + wide + ", " + number(maximum(to)));
            auto invalid = instruction("or i1 " + low + ", " + high);
            guard(invalid, "P0004", span);
        }
        if (from.bits() == to.bits()) {
            return value;
        }
        return instruction(std::string(from.bits() > to.bits() ? "trunc "
                                       : from.signed_int()     ? "sext "
                                                               : "zext ") +
                           ty(from) + " " + value + " to " + ty(to));
    }
    std::string arithmetic(const Expr& e, const std::string& a, const std::string& b) {
        auto t = e.args[0]->type;
        auto type = ty(t);
        auto op = e.text;
        if (t.floating()) {
            if (op == "+" || op == "-" || op == "*" || op == "/") {
                return instruction(std::string(op == "+"   ? "fadd "
                                               : op == "-" ? "fsub "
                                               : op == "*" ? "fmul "
                                                           : "fdiv ") +
                                   type + " " + a + ", " + b);
            }
            auto predicate = op == "=="   ? "oeq"
                             : op == "!=" ? "une"
                             : op == "<"  ? "olt"
                             : op == "<=" ? "ole"
                             : op == ">"  ? "ogt"
                                          : "oge";
            return instruction("fcmp " + std::string(predicate) + " " + type + " " + a + ", " + b);
        }
        if (op == "+" || op == "-" || op == "*") {
            auto stem = std::string(t.signed_int() ? "s" : "u") + (op == "+"   ? "add"
                                                                   : op == "-" ? "sub"
                                                                               : "mul");
            auto intrinsic = "llvm." + stem + ".with.overflow." + type;
            if (intrinsics.insert(intrinsic).second) {
                declarations << "declare { " << type << ", i1 } @" << intrinsic << '(' << type
                             << ", " << type << ")\n";
            }
            auto pair = instruction("call { " + type + ", i1 } @" + intrinsic + "(" + type + " " +
                                    a + ", " + type + " " + b + ")");
            auto value = instruction("extractvalue { " + type + ", i1 } " + pair + ", 0");
            auto overflow = instruction("extractvalue { " + type + ", i1 } " + pair + ", 1");
            guard(overflow, "P0001", e.span);
            return value;
        }
        if (op == "/" || op == "%") {
            auto zero = instruction("icmp eq " + type + " " + b + ", 0");
            guard(zero, "P0002", e.span);
            if (t.signed_int()) {
                auto low = instruction("icmp eq " + type + " " + a + ", " + number(minimum(t)));
                auto neg = instruction("icmp eq " + type + " " + b + ", -1");
                auto invalid = instruction("and i1 " + low + ", " + neg);
                guard(invalid, "P0001", e.span);
            }
            return instruction(std::string(t.signed_int() ? "s" : "u") +
                               (op == "/" ? "div " : "rem ") + type + " " + a + ", " + b);
        }
        if (op == "<<" || op == ">>") {
            auto count = e.args[1]->type;
            auto wide = instruction(std::string(count.signed_int() ? "sext " : "zext ") +
                                    ty(count) + " " + b + " to i128");
            // Unsigned compare rejects negative sign-extended counts as well.
            auto invalid = instruction("icmp uge i128 " + wide + ", " + std::to_string(t.bits()));
            guard(invalid, "P0003", e.span);
            auto narrowed = instruction("trunc i128 " + wide + " to " + type);
            return instruction(std::string(op == "<<"       ? "shl "
                                           : t.signed_int() ? "ashr "
                                                            : "lshr ") +
                               type + " " + a + ", " + narrowed);
        }
        if (op == "&" || op == "|" || op == "^") {
            return instruction(std::string(op == "&"   ? "and "
                                           : op == "|" ? "or "
                                                       : "xor ") +
                               type + " " + a + ", " + b);
        }
        auto pred = op == "=="   ? "eq"
                    : op == "!=" ? "ne"
                    : op == "<"  ? (t.signed_int() ? "slt" : "ult")
                    : op == "<=" ? (t.signed_int() ? "sle" : "ule")
                    : op == ">"  ? (t.signed_int() ? "sgt" : "ugt")
                                 : (t.signed_int() ? "sge" : "uge");
        return instruction("icmp " + std::string(pred) + " " + type + " " + a + ", " + b);
    }
    std::string expression(const Expr& e) {
        auto value = expression_value(e);
        auto found = owned_temporaries.find(&e);
        if (found != owned_temporaries.end()) {
            line("store " + ty(e.type) + " " + value + ", ptr " + found->second.pointer);
            line("store i1 true, ptr " + found->second.flag);
            pending_temporaries.push_back(found->second);
        }
        return value;
    }
    std::string expression_value(const Expr& e) {
        if (e.constant) {
            return number(*e.constant);
        }
        if (e.floating_constant) {
            return floating_bits(*e.floating_constant);
        }
        switch (e.kind) {
        case Expr::Try: {
            auto value = expression(*e.args[0]);
            const auto& from = e.args[0]->type;
            consume(*e.args[0]);
            auto tag = instruction("extractvalue " + ty(from) + " " + value + ", 0");
            auto failed = instruction("icmp eq i32 " + tag + ", 1");
            auto error = label(), success = label();
            line("br i1 " + failed + ", label %" + error + ", label %" + success);
            begin(error);
            auto payload = instruction("extractvalue " + ty(from) + " " + value + ", 2, 0");
            auto result =
                instruction("insertvalue " + ty(current_result) + " zeroinitializer, i32 1, 0");
            result = instruction("insertvalue " + ty(current_result) + " " + result + ", " +
                                 ty(*from.error) + " " + payload + ", 2, 0");
            auto temporaries = pending_temporaries;
            flush_temporaries();
            cleanup_from(0);
            line("ret " + ty(current_result) + " " + result);
            begin(success);
            pending_temporaries = std::move(temporaries);
            return e.type.name == "void"
                       ? std::string{}
                       : instruction("extractvalue " + ty(from) + " " + value + ", 1, 0");
        }
        case Expr::Match:
            return matching(e);
        case Expr::Variant: {
            auto value = instruction("insertvalue " + ty(e.type) + " zeroinitializer, i32 " +
                                     std::to_string(e.symbol) + ", 0");
            for (size_t i = 0; i < e.args.size(); ++i) {
                auto field = expression(*e.args[i]);
                std::string operation = "insertvalue ";
                operation += ty(e.type);
                operation += ' ';
                operation += value;
                operation += ", ";
                operation += ty(e.args[i]->type);
                operation += ' ';
                operation += field;
                operation += ", ";
                operation += std::to_string(e.symbol + 1);
                operation += ", ";
                operation += std::to_string(e.field_indices[i]);
                value = instruction(operation);
            }
            for (const auto& field : e.args) {
                consume(*field);
            }
            return value;
        }
        case Expr::New: {
            auto value = expression(*e.args[0]);
            const auto& payload = *e.type.element;
            auto [ln, col] = source->position(e.span.start);
            auto size =
                "ptrtoint (ptr getelementptr (" + ty(payload) + ", ptr null, i32 1) to i64)";
            auto pointer = instruction("call ptr @coval_allocate(i64 " + size + ", ptr " +
                                       type_label(payload) + ", ptr " + source_global + ", i32 " +
                                       std::to_string(ln) + ", i32 " + std::to_string(col) + ")");
            line("store " + ty(payload) + " " + value + ", ptr " + pointer);
            consume(*e.args[0]);
            return pointer;
        }
        case Expr::Borrow:
            if (e.type.slice()) {
                auto [pointer, length] = array_storage(*e.args[0]);
                auto view = instruction("insertvalue { ptr, i64 } poison, ptr " + pointer + ", 0");
                return instruction("insertvalue { ptr, i64 } " + view + ", i64 " + length + ", 1");
            }
            return address(*e.args[0]);
        case Expr::Index:
            return instruction("load " + ty(e.type) + ", ptr " + address(e));
        case Expr::Length:
            return array_storage(*e.args[0]).second;
        case Expr::ArrayLiteral: {
            if (e.args.empty()) {
                return "zeroinitializer";
            }
            // Constant elements form one constant aggregate; a long insertvalue chain makes LLVM's
            // instruction selection superlinear (4096 elements took 20 s at -O0).
            std::vector<std::string> values;
            values.reserve(e.args.size());
            bool constant = true;
            for (const auto& element : e.args) {
                values.push_back(expression(*element));
                constant = constant && values.back().front() != '%';
            }
            const auto element_type = ty(*e.type.element);
            if (constant) {
                std::string aggregate = "[";
                for (size_t i = 0; i < values.size(); ++i) {
                    aggregate += (i ? ", " : "") + element_type + " " + values[i];
                }
                return aggregate + "]";
            }
            const auto array_type = ty(e.type);
            std::string aggregate = "poison";
            for (size_t i = 0; i < values.size(); ++i) {
                std::string text = "insertvalue ";
                text.append(array_type).append(" ").append(aggregate).append(", ");
                text.append(element_type).append(" ").append(values[i]).append(", ");
                text.append(std::to_string(i));
                aggregate = instruction(text);
            }
            return aggregate;
        }
        case Expr::Dereference:
            return instruction("load " + ty(e.type) + ", ptr " + address(e));
        case Expr::Move: {
            auto value = expression(*e.args[0]);
            if (e.type.needs_cleanup()) {
                line("store i1 false, ptr " + live(e.args[0]->symbol));
            }
            return value;
        }
        case Expr::Temporary:
            return instruction("load " + ty(e.type) + ", ptr " + address(e));
        case Expr::Null:
            return "zeroinitializer";
        case Expr::Present: {
            auto value = expression(*e.args[0]);
            auto present =
                instruction("insertvalue " + ty(e.type) + " zeroinitializer, i1 true, 0");
            auto result = instruction("insertvalue " + ty(e.type) + " " + present + ", " +
                                      ty(e.args[0]->type) + " " + value + ", 1");
            consume(*e.args[0]);
            return result;
        }
        case Expr::OptionalTest: {
            auto value = expression(*e.args[0]);
            auto present = instruction("extractvalue " + ty(e.args[0]->type) + " " + value + ", 0");
            return e.text == "!=" ? present : instruction("xor i1 " + present + ", true");
        }
        case Expr::Name:
            return instruction("load " + ty(e.type) + ", ptr " + address(e));
        case Expr::Initializer: {
            std::string aggregate = "poison";
            for (size_t i = 0; i < e.args.size(); ++i) {
                auto value = expression(*e.args[i]);
                std::string operation = "insertvalue ";
                operation += ty(e.type);
                operation += ' ';
                operation += aggregate;
                operation += ", ";
                operation += ty(e.args[i]->type);
                operation += ' ';
                operation += value;
                operation += ", ";
                operation += std::to_string(e.field_indices[i]);
                aggregate = instruction(operation);
            }
            for (const auto& arg : e.args) {
                consume(*arg);
            }
            return e.args.empty() ? "zeroinitializer" : aggregate;
        }
        case Expr::Member: {
            if (e.is_place) {
                return instruction("load " + ty(e.type) + ", ptr " + address(e));
            }
            auto aggregate = expression(*e.args[0]);
            return instruction("extractvalue " + ty(e.args[0]->type) + " " + aggregate + ", " +
                               std::to_string(e.field_indices[0]));
        }
        case Expr::Call: {
            std::string args;
            for (const auto& arg : e.args) {
                auto value = expression(*arg);
                if (!args.empty()) {
                    args += ", ";
                }
                args += ty(arg->type) + " " + value;
            }
            auto call = "call " + ty(e.type) + " @" + e.link_name + "(" + args + ")";
            for (const auto& arg : e.args) {
                consume(*arg);
            }
            if (e.type.name == "void") {
                line(call);
                return {};
            }
            return instruction(call);
        }
        case Expr::Cast:
            return cast(expression(*e.args[0]), e.args[0]->type, e.type, e.span);
        case Expr::Unary: {
            auto a = expression(*e.args[0]);
            auto type = ty(e.type);
            if (e.text == "+") {
                return a;
            }
            if (e.text == "!") {
                return instruction("xor i1 " + a + ", true");
            }
            if (e.text == "~") {
                return instruction("xor " + type + " " + a + ", -1");
            }
            if (e.type.floating()) {
                return instruction("fneg " + type + " " + a);
            }
            Expr subtract;
            subtract.text = "-";
            subtract.span = e.span;
            auto dummy = std::make_unique<Expr>();
            dummy->type = e.type;
            subtract.args.push_back(std::move(dummy));
            return arithmetic(subtract, "0", a);
        }
        case Expr::Binary: {
            auto a = expression(*e.args[0]);
            if (e.text == "??") {
                auto present = instruction("extractvalue " + ty(e.args[0]->type) + " " + a + ", 0");
                consume(*e.args[0]);
                auto yes = label(), no = label(), end = label();
                line("br i1 " + present + ", label %" + yes + ", label %" + no);
                begin(yes);
                auto payload = instruction("extractvalue " + ty(e.args[0]->type) + " " + a + ", 1");
                auto yes_origin = current;
                jump(end);
                begin(no);
                auto fallback = expression(*e.args[1]);
                consume(*e.args[1]);
                auto no_origin = current;
                jump(end);
                begin(end);
                return instruction("phi " + ty(e.type) + " [ " + payload + ", %" + yes_origin +
                                   " ], [ " + fallback + ", %" + no_origin + " ]");
            }
            if (e.text == "&&" || e.text == "||") {
                auto origin = current, rhs = label(), end = label();
                bool conjunction = e.text == "&&";
                line("br i1 " + a + ", label %" + (conjunction ? rhs : end) + ", label %" +
                     (conjunction ? end : rhs));
                begin(rhs);
                auto b = expression(*e.args[1]);
                auto right_origin = current;
                jump(end);
                begin(end);
                return instruction("phi i1 [ " + std::string(conjunction ? "false" : "true") +
                                   ", %" + origin + " ], [ " + b + ", %" + right_origin + " ]");
            }
            auto b = expression(*e.args[1]);
            return arithmetic(e, a, b);
        }
        default:
            throw std::runtime_error("internal error: unchecked literal reached LLVM lowering");
        }
    }
    std::string matching(const Expr& e) {
        const bool borrowed = e.args[0]->type.reference();
        const auto& type = borrowed ? *e.args[0]->type.element : e.args[0]->type;
        const auto* storage = borrowed ? nullptr : &matches.at(&e);
        const auto& enumeration = *program.enumerations->at(type.name);
        auto scrutinee = expression(*e.args[0]);
        std::string tag;
        if (borrowed) {
            auto pointer = instruction("getelementptr " + ty(enumeration.type) + ", ptr " +
                                       scrutinee + ", i32 0, i32 0");
            tag = instruction("load i32, ptr " + pointer);
        } else {
            line("store " + ty(enumeration.type) + " " + scrutinee + ", ptr " + storage->pointer);
            consume(*e.args[0]);
            tag = instruction("extractvalue " + ty(enumeration.type) + " " + scrutinee + ", 0");
        }
        auto end = label(), invalid = label();
        std::vector<std::string> arms;
        auto fallback = invalid;
        for (const auto& arm : e.arms) {
            arms.push_back(label());
            if (arm->wildcard) {
                fallback = arms.back();
            }
        }
        std::string dispatch = "switch i32 " + tag + ", label %" + fallback + " [";
        for (size_t i = 0; i < e.arms.size(); ++i) {
            if (!e.arms[i]->wildcard) {
                dispatch +=
                    " i32 " + std::to_string(e.arms[i]->variant_index) + ", label %" + arms[i];
            }
        }
        dispatch += " ]";
        line(dispatch);
        begin(invalid);
        line("unreachable");
        auto outer_temporaries = pending_temporaries;
        if (e.statement_match) {
            scopes.emplace_back();
            for (const auto& resource : pending_temporaries) {
                scopes.back().push_back(resource);
            }
            pending_temporaries.clear();
            outer_temporaries.clear();
        }
        std::vector<std::pair<std::string, std::string>> incoming;
        bool normal = false;
        for (size_t arm_index = 0; arm_index < e.arms.size(); ++arm_index) {
            const auto& arm = *e.arms[arm_index];
            begin(arms[arm_index]);
            pending_temporaries = outer_temporaries;
            scopes.emplace_back();
            if (arm.wildcard) {
                if (!borrowed && enumeration.type.needs_cleanup()) {
                    line("store i1 true, ptr " + storage->flag);
                    scopes.back().push_back(
                        ResourceSlot{storage->pointer, storage->flag, enumeration.type});
                }
            } else {
                const auto& fields = enumeration.variants[arm.variant_index].fields;
                for (size_t i = 0; i < fields.size(); ++i) {
                    auto found = std::find(arm.field_indices.begin(), arm.field_indices.end(), i);
                    auto binding = static_cast<size_t>(found - arm.field_indices.begin());
                    if (found != arm.field_indices.end() && arm.symbols[binding] >= 0) {
                        auto value = borrowed
                                         ? instruction("getelementptr " + ty(enumeration.type) +
                                                       ", ptr " + scrutinee + ", i32 0, i32 " +
                                                       std::to_string(arm.variant_index + 1) +
                                                       ", i32 " + std::to_string(i))
                                         : instruction("extractvalue " + ty(enumeration.type) +
                                                       " " + scrutinee + ", " +
                                                       std::to_string(arm.variant_index + 1) +
                                                       ", " + std::to_string(i));
                        auto symbol = arm.symbols[binding];
                        line("store " + ty(arm.types[binding]) + " " + value + ", ptr " +
                             slot(symbol));
                        if (!borrowed && fields[i].type.needs_cleanup()) {
                            line("store i1 true, ptr " + live(symbol));
                            scopes.back().push_back(local_resource(symbol, fields[i].type));
                        }
                    } else if (!borrowed && fields[i].type.needs_cleanup()) {
                        auto pointer = instruction("getelementptr " + ty(enumeration.type) +
                                                   ", ptr " + storage->pointer + ", i32 0, i32 " +
                                                   std::to_string(arm.variant_index + 1) +
                                                   ", i32 " + std::to_string(i));
                        const auto& flag = storage->fields[arm.variant_index][i];
                        line("store i1 true, ptr " + flag);
                        scopes.back().push_back(ResourceSlot{pointer, flag, fields[i].type});
                    }
                }
            }
            std::string result;
            if (arm.body) {
                statement(*arm.body);
            } else {
                result = expression(*arm.expr);
                consume(*arm.expr);
            }
            if (!ended) {
                while (pending_temporaries.size() > outer_temporaries.size()) {
                    guarded_drop(pending_temporaries.back());
                    pending_temporaries.pop_back();
                }
                cleanup_from(scopes.size() - 1);
                incoming.emplace_back(result, current);
                normal = true;
                jump(end);
            }
            scopes.pop_back();
        }
        pending_temporaries = std::move(outer_temporaries);
        if (!normal) {
            if (e.statement_match) {
                scopes.pop_back();
            }
            ended = true;
            return {};
        }
        begin(end);
        std::string result;
        if (e.type.name != "void") {
            std::string phi = "phi " + ty(e.type);
            for (size_t i = 0; i < incoming.size(); ++i) {
                phi += i ? ", [ " : " [ ";
                phi += incoming[i].first;
                phi += ", %";
                phi += incoming[i].second;
                phi += " ]";
            }
            result = instruction(phi);
        }
        if (e.statement_match) {
            cleanup_from(scopes.size() - 1);
            scopes.pop_back();
        }
        return result;
    }
    void expression_allocas(const Expr& e) {
        if (e.kind == Expr::Match) {
            if (!e.args[0]->type.reference()) {
                const auto& enumeration = *program.enumerations->at(e.args[0]->type.name);
                auto name = "%match" + std::to_string(matches.size());
                MatchSlot storage{name, name + ".live", {}};
                line(name + " = alloca " + ty(enumeration.type));
                line(storage.flag + " = alloca i1");
                line("store i1 false, ptr " + storage.flag);
                for (size_t v = 0; v < enumeration.variants.size(); ++v) {
                    std::vector<std::string> flags;
                    for (size_t f = 0; f < enumeration.variants[v].fields.size(); ++f) {
                        auto flag = name + ".field" + std::to_string(v) + "." + std::to_string(f);
                        flags.push_back(flag);
                        if (enumeration.variants[v].fields[f].type.needs_cleanup()) {
                            line(flag + " = alloca i1");
                            line("store i1 false, ptr " + flag);
                        }
                    }
                    storage.fields.push_back(std::move(flags));
                }
                matches.emplace(&e, std::move(storage));
            }
            for (const auto& arm : e.arms) {
                for (size_t i = 0; i < arm->symbols.size(); ++i) {
                    if (arm->symbols[i] >= 0) {
                        line(slot(arm->symbols[i]) + " = alloca " + ty(arm->types[i]));
                        if (arm->types[i].needs_cleanup()) {
                            line(live(arm->symbols[i]) + " = alloca i1");
                            line("store i1 false, ptr " + live(arm->symbols[i]));
                        }
                    }
                }
                if (arm->expr) {
                    expression_allocas(*arm->expr);
                } else {
                    allocas(*arm->body);
                }
            }
        }
        if (e.kind == Expr::Temporary) {
            line(slot(e.symbol) + " = alloca " + ty(e.type));
            if (e.type.needs_cleanup()) {
                line(live(e.symbol) + " = alloca i1");
                line("store i1 false, ptr " + live(e.symbol));
            }
        } else if (e.type.needs_cleanup() && !e.is_place) {
            auto id = std::to_string(owned_temporary_id++);
            ResourceSlot resource{"%ot" + id, "%otlive" + id, e.type};
            line(resource.pointer + " = alloca " + ty(e.type));
            line(resource.flag + " = alloca i1");
            line("store i1 false, ptr " + resource.flag);
            owned_temporaries.emplace(&e, std::move(resource));
        }
        for (const auto& arg : e.args) {
            expression_allocas(*arg);
        }
    }
    void allocas(const Stmt& st) {
        if (st.kind == Stmt::Defer) {
            auto name = "%defer" + std::to_string(deferred_calls.size());
            DeferredSlot deferred{name + ".live", {}};
            line(deferred.flag + " = alloca i1");
            line("store i1 false, ptr " + deferred.flag);
            for (size_t i = 0; i < st.expr->args.size(); ++i) {
                auto argument = name + ".arg" + std::to_string(i);
                line(argument + " = alloca " + ty(st.expr->args[i]->type));
                deferred.arguments.push_back(std::move(argument));
            }
            deferred_calls.emplace(&st, std::move(deferred));
        }
        if (st.kind == Stmt::Binding || st.kind == Stmt::IfLet) {
            line(slot(st.symbol) + " = alloca " + ty(st.type));
            if (st.type.needs_cleanup()) {
                line(live(st.symbol) + " = alloca i1");
                line("store i1 false, ptr " + live(st.symbol));
            }
        }
        for (auto e : {st.expr.get(), st.condition.get(), st.place.get()}) {
            if (e) {
                expression_allocas(*e);
            }
        }
        for (const auto& child : st.statements) {
            allocas(*child);
        }
        for (auto p : {st.init.get(), st.increment.get(), st.body.get(), st.otherwise.get()}) {
            if (p) {
                allocas(*p);
            }
        }
    }
    void statement(const Stmt& st) {
        if (ended) {
            return;
        }
        switch (st.kind) {
        case Stmt::Block:
            scopes.emplace_back();
            for (const auto& child : st.statements) {
                statement(*child);
            }
            if (!ended) {
                cleanup_from(scopes.size() - 1);
            }
            scopes.pop_back();
            break;
        case Stmt::Binding: {
            auto value = expression(*st.expr);
            line("store " + ty(st.type) + " " + value + ", ptr " + slot(st.symbol));
            consume(*st.expr);
            if (st.type.needs_cleanup()) {
                line("store i1 true, ptr " + live(st.symbol));
                scopes.back().push_back(local_resource(st.symbol, st.type));
            }
            flush_temporaries();
            break;
        }
        case Stmt::Assign: {
            auto target = address(*st.place);
            std::string value;
            if (st.op == "=") {
                value = expression(*st.expr);
            } else {
                auto old = instruction("load " + ty(st.type) + ", ptr " + target);
                auto rhs = expression(*st.expr->args[1]);
                value = arithmetic(*st.expr, old, rhs);
            }
            if (st.type.needs_cleanup()) {
                if (st.place->kind == Expr::Name) {
                    guarded_drop(local_resource(st.place->symbol, st.type));
                    line("store i1 true, ptr " + live(st.place->symbol));
                } else {
                    drop_at(st.type, target);
                }
                consume(*st.expr);
            }
            line("store " + ty(st.type) + " " + value + ", ptr " + target);
            flush_temporaries();
            break;
        }
        case Stmt::Expression:
        case Stmt::Discard:
            expression(*st.expr);
            flush_temporaries();
            break;
        case Stmt::Match:
            expression(*st.expr);
            if (!ended) {
                flush_temporaries();
            }
            break;
        case Stmt::Defer: {
            const auto& deferred = deferred_calls.at(&st);
            for (size_t i = 0; i < st.expr->args.size(); ++i) {
                const auto& argument = *st.expr->args[i];
                auto value = expression(argument);
                line("store " + ty(argument.type) + " " + value + ", ptr " + deferred.arguments[i]);
            }
            for (const auto& argument : st.expr->args) {
                consume(*argument);
            }
            line("store i1 true, ptr " + deferred.flag);
            scopes.back().emplace_back(&st);
            flush_temporaries();
            break;
        }
        case Stmt::Return: {
            if (st.expr) {
                auto value = expression(*st.expr);
                consume(*st.expr);
                flush_temporaries();
                cleanup_from(0);
                line(st.expr->type.name == "void" ? "ret void"
                                                  : "ret " + ty(st.expr->type) + " " + value);
            } else {
                flush_temporaries();
                cleanup_from(0);
                line("ret void");
            }
            ended = true;
            break;
        }
        case Stmt::If:
        case Stmt::IfLet: {
            auto value = expression(*st.condition);
            auto cond =
                st.kind == Stmt::IfLet
                    ? instruction("extractvalue " + ty(st.condition->type) + " " + value + ", 0")
                    : value;
            if (st.kind == Stmt::IfLet) {
                consume(*st.condition);
            }
            flush_temporaries();
            auto yes = label(), no = label(), end = label();
            line("br i1 " + cond + ", label %" + yes + ", label %" + no);
            begin(yes);
            scopes.emplace_back();
            if (st.kind == Stmt::IfLet) {
                auto payload =
                    instruction("extractvalue " + ty(st.condition->type) + " " + value + ", 1");
                line("store " + ty(st.type) + " " + payload + ", ptr " + slot(st.symbol));
                if (st.type.needs_cleanup()) {
                    line("store i1 true, ptr " + live(st.symbol));
                    scopes.back().push_back(local_resource(st.symbol, st.type));
                }
            }
            statement(*st.body);
            bool a = ended;
            if (!ended) {
                cleanup_from(scopes.size() - 1);
            }
            scopes.pop_back();
            jump(end);
            begin(no);
            if (st.otherwise) {
                statement(*st.otherwise);
            }
            bool b = ended;
            jump(end);
            if (a && b) {
                ended = true;
            } else {
                begin(end);
            }
            break;
        }
        case Stmt::While:
        case Stmt::For: {
            scopes.emplace_back();
            if (st.init) {
                statement(*st.init);
            }
            auto head = label(), body = label(), step = label(), exit = label();
            jump(head);
            begin(head);
            auto cond = st.condition ? expression(*st.condition) : "true";
            flush_temporaries();
            line("br i1 " + cond + ", label %" + body + ", label %" + exit);
            begin(body);
            loops.push_back({exit, step});
            loop_scopes.push_back(scopes.size());
            statement(*st.body);
            jump(step);
            begin(step);
            scopes.emplace_back();
            if (st.increment) {
                statement(*st.increment);
            }
            cleanup_from(scopes.size() - 1);
            scopes.pop_back();
            jump(head);
            loops.pop_back();
            loop_scopes.pop_back();
            begin(exit);
            cleanup_from(scopes.size() - 1);
            scopes.pop_back();
            break;
        }
        case Stmt::Break:
            flush_temporaries();
            cleanup_from(loop_scopes.back());
            jump(loops.back().first);
            break;
        case Stmt::Continue:
            flush_temporaries();
            cleanup_from(loop_scopes.back());
            jump(loops.back().second);
            break;
        }
    }

  public:
    explicit Backend(const Program& program, bool trace_resources)
        : program(program), trace_resources(trace_resources) {}
    std::string run() {
        for (const auto& unit : program.units) {
            for (const auto& enumeration : unit->module.enumerations) {
                declarations << ty(enumeration.type) << " = type { i32";
                for (const auto& variant : enumeration.variants) {
                    declarations << ", {";
                    for (size_t i = 0; i < variant.fields.size(); ++i) {
                        declarations << (i ? ", " : "") << ty(variant.fields[i].type);
                    }
                    declarations << '}';
                }
                declarations << " }\n";
            }
            for (const auto& structure : unit->module.structures) {
                declarations << ty(structure.type) << " = type {";
                for (size_t i = 0; i < structure.fields.size(); ++i) {
                    declarations << (i ? ", " : "") << ty(structure.fields[i].type);
                }
                declarations << "}\n";
            }
        }
        for (size_t index : program.order) {
            const auto& unit = *program.units[index];
            source = unit.source;
            for (const auto& c : unit.module.constants) {
                auto value = c.expr->floating_constant ? floating_bits(*c.expr->floating_constant)
                                                       : number(*c.expr->constant);
                globals << '@' << c.link_name << " = internal constant " << ty(c.type) << ' '
                        << value << '\n';
            }
            source_global = "@.source." + std::to_string(index);
            globals << source_global << " = private unnamed_addr constant ["
                    << source->path.size() + 1 << " x i8] c\"" << llvm_bytes(source->path)
                    << "\"\n";
            for (const auto& f : unit.module.functions) {
                current_result = f.result;
                temporary = 0;
                owned_temporary_id = 0;
                owned_temporaries.clear();
                deferred_calls.clear();
                matches.clear();
                pending_temporaries.clear();
                scopes = {{}};
                code << "define internal " << ty(f.result) << " @" << f.link_name << '(';
                for (size_t i = 0; i < f.parameters.size(); ++i) {
                    code << (i ? ", " : "") << ty(f.parameters[i].type) << " %arg" << i;
                }
                code << ")";
                if (f.inline_hint == "inline") {
                    code << " inlinehint";
                } else if (f.inline_hint == "noinline") {
                    code << " noinline";
                }
                // Large frames (arrays) must touch each guard page: Windows uses __chkstk; other
                // targets need explicit probes so a frame cannot skip past the stack guard.
                if (std::string_view{program.target->os} != "windows") {
                    code << " \"probe-stack\"=\"inline-asm\"";
                }
                code << " {\n";
                begin("entry");
                for (size_t i = 0; i < f.parameters.size(); ++i) {
                    const auto& p = f.parameters[i];
                    line(slot(p.symbol) + " = alloca " + ty(p.type));
                    line("store " + ty(p.type) + " %arg" + std::to_string(i) + ", ptr " +
                         slot(p.symbol));
                    if (p.type.needs_cleanup()) {
                        line(live(p.symbol) + " = alloca i1");
                        line("store i1 true, ptr " + live(p.symbol));
                        scopes.back().push_back(local_resource(p.symbol, p.type));
                    }
                }
                allocas(*f.body);
                statement(*f.body);
                if (!ended) {
                    cleanup_from(0);
                    line(f.result.name == "void" ? "ret void" : "unreachable");
                }
                code << "}\n\n";
            }
        }
        for (const auto& f : program.units[0]->module.functions) {
            if (f.name == "main") {
                code << "define i32 @main() {\nentry:\n";
                if (f.result.name == "void") {
                    code << "  call void @" << f.link_name << "()\n  ret i32 0\n";
                } else {
                    code << "  %status = call i32 @" << f.link_name << "()\n  ret i32 %status\n";
                }
                code << "}\n";
            }
        }
        for (size_t i = 0; i < drop_types.size(); ++i) {
            // Emitting a child helper can grow the queue.
            auto type = drop_types[i];
            temporary = 0;
            code << "define internal void @" << drop_names.at(type.name) << "(ptr %object) {\n";
            begin("entry");
            if (type.form == Type::Owner) {
                auto payload = instruction("load ptr, ptr %object");
                drop_at(*type.element, payload);
                line("call void @coval_deallocate(ptr " + payload + ", ptr " +
                     type_label(*type.element) + ")");
            } else if (type.form == Type::Optional) {
                auto tag = instruction("getelementptr " + ty(type) + ", ptr %object, i32 0, i32 0");
                auto active = instruction("load i1, ptr " + tag);
                auto yes = label(), end = label();
                std::string branch = "br i1 ";
                branch += active;
                branch += ", label %";
                branch += yes;
                branch += ", label %";
                branch += end;
                line(branch);
                begin(yes);
                auto payload =
                    instruction("getelementptr " + ty(type) + ", ptr %object, i32 0, i32 1");
                drop_at(*type.element, payload);
                jump(end);
                begin(end);
            } else if (type.traits && type.traits->enumeration) {
                if (trace_resources && type.form != Type::Result) {
                    line("call void @coval_note_drop(ptr " + type_label(type) + ")");
                }
                const auto& enumeration = *program.enumerations->at(type.name);
                auto tag_pointer =
                    instruction("getelementptr " + ty(type) + ", ptr %object, i32 0, i32 0");
                auto tag = instruction("load i32, ptr " + tag_pointer);
                auto end = label(), invalid = label();
                std::vector<std::string> variants;
                std::string dispatch = "switch i32 ";
                dispatch += tag;
                dispatch += ", label %";
                dispatch += invalid;
                dispatch += " [";
                for (size_t v = 0; v < enumeration.variants.size(); ++v) {
                    variants.push_back(label());
                    dispatch += " i32 " + std::to_string(v) + ", label %" + variants.back();
                }
                dispatch += " ]";
                line(dispatch);
                begin(invalid);
                line("unreachable");
                for (size_t v = 0; v < enumeration.variants.size(); ++v) {
                    begin(variants[v]);
                    const auto& fields = enumeration.variants[v].fields;
                    for (size_t f = fields.size(); f > 0; --f) {
                        if (fields[f - 1].type.needs_cleanup()) {
                            auto pointer = instruction(
                                "getelementptr " + ty(type) + ", ptr %object, i32 0, i32 " +
                                std::to_string(v + 1) + ", i32 " + std::to_string(f - 1));
                            drop_at(fields[f - 1].type, pointer);
                        }
                    }
                    jump(end);
                }
                begin(end);
            } else {
                if (trace_resources) {
                    line("call void @coval_note_drop(ptr " + type_label(type) + ")");
                }
                const auto& structure = *program.structures->at(type.name);
                if (structure.destructor) {
                    line("call void @" + structure.destructor->link_name + "(ptr %object)");
                }
                for (size_t field = structure.fields.size(); field > 0; --field) {
                    const auto& member = structure.fields[field - 1];
                    if (member.type.needs_cleanup()) {
                        auto pointer =
                            instruction("getelementptr " + ty(type) + ", ptr %object, i32 0, i32 " +
                                        std::to_string(field - 1));
                        drop_at(member.type, pointer);
                    }
                }
            }
            line("ret void");
            code << "}\n\n";
        }
        return "; Coval typed value lowering; runtime checks precede optimization\n" +
               std::string("target triple = \"") + program.target->llvm_triple + "\"\n" +
               globals.str() + "\ndeclare void @coval_panic(ptr, ptr, i32, i32) noreturn\n" +
               "declare ptr @coval_allocate(i64, ptr, ptr, i32, i32)\n"
               "declare void @coval_deallocate(ptr, ptr)\n"
               "declare void @coval_note_drop(ptr)\n" +
               declarations.str() + "\n" + code.str();
    }
};
} // namespace
std::string llvm_ir(const Program& program, bool trace_resources) {
    return Backend(program, trace_resources).run();
}
} // namespace coval
