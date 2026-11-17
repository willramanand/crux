#include "lowering/backend.hpp"

namespace coval::lowering {
std::string Backend::live(int symbol) {
    return "%live" + std::to_string(symbol);
}
Backend::ResourceSlot Backend::local_resource(int symbol, const Type& type) {
    return {slot(symbol), live(symbol), type};
}
void Backend::drop_at(const Type& type, const std::string& pointer) {
    if (type.needs_cleanup()) {
        line("call void @" + drop_name(type) + "(ptr " + pointer + ")");
    }
}
void Backend::guarded_drop(const ResourceSlot& resource) {
    auto active = instruction("load i1, ptr " + resource.flag);
    auto yes = label(), end = label();
    line("br i1 " + active + ", label %" + yes + ", label %" + end);
    begin(yes);
    line("store i1 false, ptr " + resource.flag);
    drop_at(resource.type, resource.pointer);
    jump(end);
    begin(end);
}
void Backend::cleanup_from(size_t depth) {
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
void Backend::cleanup_deferred(const Stmt& st) {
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
void Backend::flush_temporaries() {
    for (auto action = pending_temporaries.rbegin(); action != pending_temporaries.rend();
         ++action) {
        guarded_drop(*action);
    }
    pending_temporaries.clear();
}
void Backend::consume(const Expr& e) {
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
void Backend::expression_allocas(const Expr& e) {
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
void Backend::allocas(const Stmt& st) {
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
void Backend::statement(const Stmt& st) {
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
} // namespace coval::lowering
