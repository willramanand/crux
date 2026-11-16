#include "cairn.hpp"

#include <cmath>
#include <iomanip>
#include <limits>

namespace cairn {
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
    if (t.reference()) {
        return "ptr";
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
                             : "%crn_" + t.name;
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
    std::string source_global;
    std::ostringstream globals, declarations, code;
    std::set<std::string> intrinsics;
    int temporary = 0, label_id = 0, message_id = 0;
    bool ended = false;
    std::string current;
    std::vector<std::pair<std::string, std::string>> loops;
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
        case Expr::Temporary: {
            auto value = expression(*e.args[0]);
            line("store " + ty(e.type) + " " + value + ", ptr " + slot(e.symbol));
            return slot(e.symbol);
        }
        default:
            throw std::logic_error("internal error: non-place address requested");
        }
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
        line("call void @cairn_panic(ptr " + name + ", ptr " + source_global + ", i32 " +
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
        if (e.constant) {
            return number(*e.constant);
        }
        if (e.floating_constant) {
            return floating_bits(*e.floating_constant);
        }
        switch (e.kind) {
        case Expr::Borrow:
            return address(*e.args[0]);
        case Expr::Dereference:
            return instruction("load " + ty(e.type) + ", ptr " + address(e));
        case Expr::Move:
            return expression(*e.args[0]);
        case Expr::Null:
            return "zeroinitializer";
        case Expr::Present: {
            auto value = expression(*e.args[0]);
            auto present =
                instruction("insertvalue " + ty(e.type) + " zeroinitializer, i1 true, 0");
            return instruction("insertvalue " + ty(e.type) + " " + present + ", " +
                               ty(e.args[0]->type) + " " + value + ", 1");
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
                auto yes = label(), no = label(), end = label();
                line("br i1 " + present + ", label %" + yes + ", label %" + no);
                begin(yes);
                auto payload = instruction("extractvalue " + ty(e.args[0]->type) + " " + a + ", 1");
                auto yes_origin = current;
                jump(end);
                begin(no);
                auto fallback = expression(*e.args[1]);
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
    void expression_allocas(const Expr& e) {
        if (e.kind == Expr::Temporary) {
            line(slot(e.symbol) + " = alloca " + ty(e.type));
        }
        for (const auto& arg : e.args) {
            expression_allocas(*arg);
        }
    }
    void allocas(const Stmt& st) {
        if (st.kind == Stmt::Binding || st.kind == Stmt::IfLet) {
            line(slot(st.symbol) + " = alloca " + ty(st.type));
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
            for (const auto& child : st.statements) {
                statement(*child);
            }
            break;
        case Stmt::Binding: {
            auto value = expression(*st.expr);
            line("store " + ty(st.type) + " " + value + ", ptr " + slot(st.symbol));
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
            line("store " + ty(st.type) + " " + value + ", ptr " + target);
            break;
        }
        case Stmt::Expression:
            expression(*st.expr);
            break;
        case Stmt::Return: {
            if (st.expr) {
                auto value = expression(*st.expr);
                line(st.expr->type.name == "void" ? "ret void"
                                                  : "ret " + ty(st.expr->type) + " " + value);
            } else {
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
            auto yes = label(), no = label(), end = label();
            line("br i1 " + cond + ", label %" + yes + ", label %" + no);
            begin(yes);
            if (st.kind == Stmt::IfLet) {
                auto payload =
                    instruction("extractvalue " + ty(st.condition->type) + " " + value + ", 1");
                line("store " + ty(st.type) + " " + payload + ", ptr " + slot(st.symbol));
            }
            statement(*st.body);
            bool a = ended;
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
            if (st.init) {
                statement(*st.init);
            }
            auto head = label(), body = label(), step = label(), exit = label();
            jump(head);
            begin(head);
            auto cond = st.condition ? expression(*st.condition) : "true";
            line("br i1 " + cond + ", label %" + body + ", label %" + exit);
            begin(body);
            loops.push_back({exit, step});
            statement(*st.body);
            jump(step);
            begin(step);
            if (st.increment) {
                statement(*st.increment);
            }
            jump(head);
            loops.pop_back();
            begin(exit);
            break;
        }
        case Stmt::Break:
            jump(loops.back().first);
            break;
        case Stmt::Continue:
            jump(loops.back().second);
            break;
        }
    }

  public:
    explicit Backend(const Program& program) : program(program) {}
    std::string run() {
        for (const auto& unit : program.units) {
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
                temporary = 0;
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
                code << " {\n";
                begin("entry");
                for (size_t i = 0; i < f.parameters.size(); ++i) {
                    const auto& p = f.parameters[i];
                    line(slot(p.symbol) + " = alloca " + ty(p.type));
                    line("store " + ty(p.type) + " %arg" + std::to_string(i) + ", ptr " +
                         slot(p.symbol));
                }
                allocas(*f.body);
                statement(*f.body);
                if (!ended) {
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
        return "; Cairn typed value lowering; runtime checks precede optimization\n" +
               globals.str() + "\ndeclare void @cairn_panic(ptr, ptr, i32, i32) noreturn\n" +
               declarations.str() + "\n" + code.str();
    }
};
} // namespace
std::string llvm_ir(const Program& program) {
    return Backend(program).run();
}
} // namespace cairn
