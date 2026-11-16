#include "cairn.hpp"

namespace cairn {
namespace {
struct Binding { Type type; int id; bool mut; std::optional<Wide> constant; };
class Checker {
    Source& s; Module& module;
    Unit& unit; Program& program;
    std::map<std::string,Function*> functions;
    std::vector<std::map<std::string,Binding>> scopes{1};
    int next_id=0, loops=0;
    Type result;
    std::pair<Module*,std::string> qualified(const std::string& name,Span span) {
        auto dot=name.find('.'); auto alias=name.substr(0,dot),member=name.substr(dot+1);
        for(auto i=scopes.rbegin();i!=scopes.rend();++i) if(i->contains(alias)) s.fail("E0102","binding '"+alias+"' is not a module",span);
        auto import=unit.imports.find(alias);
        if(import==unit.imports.end()) s.fail("E0110","unknown module alias '"+alias+"'",span);
        if(member.find('.')!=std::string::npos) s.fail("E0110","module access requires alias.symbol",span);
        return {&program.units[import->second]->module,member};
    }
    Function* find_function(const std::string& name,Span span) {
        if(name.find('.')==std::string::npos) {
            auto it=functions.find(name); return it==functions.end()?nullptr:it->second;
        }
        auto [target,member]=qualified(name,span);
        for(auto& f:target->functions) if(f.name==member) {
            if(!f.public_symbol) s.fail("E0111","function '"+name+"' is private to module "+target->name,span);
            return &f;
        }
        return nullptr;
    }
    Binding lookup(const std::string& name,Span span) {
        if(name.find('.')!=std::string::npos) {
            auto [target,member]=qualified(name,span);
            for(const auto& c:target->constants) if(c.name==member) {
                if(!c.public_symbol) s.fail("E0111","constant '"+name+"' is private to module "+target->name,span);
                return {c.type,c.symbol,false,c.expr->constant};
            }
            s.fail("E0100","unknown constant '"+name+"'",span);
        }
        for(auto i=scopes.rbegin();i!=scopes.rend();++i) if(i->contains(name)) return i->at(name);
        s.fail("E0100","unknown binding '"+name+"'",span);
    }
    int bind(const std::string& name,Type type,bool mut,Span span,std::optional<Wide> constant={}) {
        if(type.name=="void") s.fail("E0102","void cannot be used as a value type",span);
        if(scopes.back().contains(name)) s.fail("E0101","duplicate name in the same block: '"+name+"'",span);
        int id=next_id++; scopes.back()[name]={type,id,mut,constant}; return id;
    }
    void coerce(E& e,Type target) {
        if(e->type==target) return;
        if(e->type.integer()&&target.integer()&&e->type.signed_int()==target.signed_int()&&e->type.bits()<target.bits()) {
            auto cast=std::make_unique<Expr>(); cast->kind=Expr::Cast; cast->type=target; cast->cast_type=target;
            cast->span=e->span; cast->constant=e->constant; cast->args.push_back(std::move(e)); e=std::move(cast); return;
        }
        s.fail("E0102","expected "+target.name+", found "+e->type.name+"; use an explicit checked 'as' conversion",e->span);
    }
    Wide integer(const Expr& e,Type t,bool negative=false) {
        std::string digits=e.text; unsigned base=10; size_t i=0;
        if(digits.starts_with("0x")) {base=16;i=2;} else if(digits.starts_with("0b")) {base=2;i=2;}
        if(i==digits.size()) s.fail("E0003","integer literal requires digits",e.span);
        Wide limit=negative? -minimum(t):maximum(t), value=0; bool previous_digit=false;
        for(;i<digits.size();++i) {
            char c=digits[i];
            if(c=='_') {
                if(!previous_digit||i+1==digits.size()) s.fail("E0003","numeric separators must occur between digits",e.span);
                previous_digit=false; continue;
            }
            unsigned d=c>='0'&&c<='9'?static_cast<unsigned>(c-'0'):c>='a'&&c<='f'?static_cast<unsigned>(c-'a'+10):c>='A'&&c<='F'?static_cast<unsigned>(c-'A'+10):99;
            if(d>=base) s.fail("E0003","invalid digit in integer literal",e.span);
            if(value>(limit-static_cast<Wide>(d))/base || static_cast<Wide>(d)>limit)
                s.fail("E0501","integer literal is outside the range of "+t.name,e.span);
            value=value*base+d; previous_digit=true;
        }
        return negative?-value:value;
    }
    std::optional<Type> hint(const E& e) {
        if(e->kind==Expr::Boolean) return Type{"bool"};
        if(e->kind==Expr::Name) return lookup(e->text,e->span).type;
        if(e->kind==Expr::Call) { auto f=find_function(e->text,e->span); if(f) return f->result; }
        if(e->kind==Expr::Cast) return e->cast_type;
        if(e->kind==Expr::Unary) return e->text=="!"?std::optional<Type>{Type{"bool"}}:hint(e->args[0]);
        if(e->kind==Expr::Binary) {
            auto op=e->text;
            if(op=="=="||op=="!="||op=="<"||op=="<="||op==">"||op==">="||op=="&&"||op=="||") return Type{"bool"};
            auto a=hint(e->args[0]),b=hint(e->args[1]);
            if(a&&b&&a->integer()&&b->integer()&&a->signed_int()==b->signed_int()) return a->bits()>b->bits()?a:b;
            return a?a:b;
        }
        return {};
    }
    Wide fold(const std::string& op,Wide a,Wide b,Type t,Span span) {
        Wide v=0,low=minimum(t),high=maximum(t);
        auto invalid=[&] { s.fail("E0501","invalid constant arithmetic: '"+op+"' for "+t.name,span); };
        if(op=="+") v=a+b;
        else if(op=="-") v=a-b;
        else if(op=="*") {
            // Bound magnitudes before multiplication: even u64*u64 never overflows the host Wide.
            Wide aa=a<0?-a:a,bb=b<0?-b:b,limit=(a<0)!=(b<0)?-low:high;
            if(bb && aa>limit/bb) invalid(); v=a*b;
        } else if(op=="/"||op=="%") {
            if(b==0||(a==low&&b==-1&&t.signed_int())) invalid();
            v=op=="/"?a/b:a%b;
        } else if(op=="<<"||op==">>") {
            if(b<0||b>=t.bits()) invalid();
            Wide mask=(Wide{1}<<t.bits())-1;
            if(op=="<<") {
                v=((a&mask)<<static_cast<int>(b))&mask;
                if(t.signed_int()&&v>high) v-=Wide{1}<<t.bits();
            } else v=a>>static_cast<int>(b);
        } else if(op=="&") v=a&b;
        else if(op=="|") v=a|b;
        else if(op=="^") v=a^b;
        else if(op=="==") return a==b;
        else if(op=="!=") return a!=b;
        else if(op=="<") return a<b;
        else if(op=="<=") return a<=b;
        else if(op==">") return a>b;
        else if(op==">=") return a>=b;
        else if(op=="&&") return a&&b;
        else if(op=="||") return a||b;
        if(v<low||v>high) invalid(); return v;
    }
    void expression(E& e,std::optional<Type> expected={}) {
        switch(e->kind) {
        case Expr::Integer:
            e->type=expected&&expected->integer()?*expected:Type{"i32"}; e->constant=integer(*e,e->type); break;
        case Expr::Boolean: e->type={"bool"}; e->constant=e->text=="true"; break;
        case Expr::Name: {
            const auto& b=lookup(e->text,e->span); e->type=b.type; e->symbol=b.id; e->constant=b.constant; break;
        }
        case Expr::Call: {
            // A local with this name shadows the module function, but is not callable.
            for(auto i=scopes.rbegin();i!=scopes.rend();++i) if(i->contains(e->text)) s.fail("E0102","binding '"+e->text+"' is not callable",e->span);
            auto function=find_function(e->text,e->span); if(!function) s.fail("E0100","unknown function '"+e->text+"'",e->span);
            auto& f=*function; e->link_name=f.link_name;
            if(e->args.size()!=f.parameters.size()) s.fail("E0102","wrong argument count for '"+e->text+"'",e->span);
            for(size_t i=0;i<e->args.size();++i) expression(e->args[i],f.parameters[i].type);
            e->type=f.result; break;
        }
        case Expr::Cast: {
            expression(e->args[0]); e->type=e->cast_type;
            if(!e->type.integer()||!e->args[0]->type.integer()) s.fail("E0102","'as' currently supports integer-to-integer conversions only",e->span);
            if(e->args[0]->constant) {
                auto value=*e->args[0]->constant;
                if(value<minimum(e->type)||value>maximum(e->type)) s.fail("E0501","constant checked cast is out of range",e->span);
                e->constant=value;
            }
            break;
        }
        case Expr::Unary: {
            Type target=e->text=="!"?Type{"bool"}:expected&&expected->integer()?*expected:hint(e->args[0]).value_or(Type{"i32"});
            if(e->text=="-"&&e->args[0]->kind==Expr::Integer&&target.integer()) {
                e->type=target; e->constant=integer(*e->args[0],target,true);
                e->args[0]->type=target; break;
            }
            expression(e->args[0],target); e->type=e->args[0]->type;
            if(e->text=="!"&&e->type.name!="bool") s.fail("E0102","logical negation requires bool",e->span);
            if(e->text!="!"&&!e->type.integer()) s.fail("E0102","numeric unary operator requires an integer",e->span);
            if(e->args[0]->constant) {
                Wide v=*e->args[0]->constant;
                if(e->text=="-") v=fold("-",0,v,e->type,e->span);
                else if(e->text=="!") v=!v;
                else if(e->text=="~") v=e->type.signed_int()?~v:(~v)&maximum(e->type);
                e->constant=v;
            }
            break;
        }
        case Expr::Binary: {
            const auto& op=e->text; bool logical=op=="&&"||op=="||";
            bool compare=op=="=="||op=="!="||op=="<"||op=="<="||op==">"||op==">=";
            auto a=hint(e->args[0]),b=hint(e->args[1]);
            Type target=logical?Type{"bool"}:(!compare&&expected&&expected->integer())?*expected:a.value_or(b.value_or(Type{"i32"}));
            if(!logical&&a&&b&&a->integer()&&b->integer()&&a->signed_int()==b->signed_int()&&b->bits()>target.bits()) target=*b;
            expression(e->args[0],target);
            bool shift=op=="<<"||op==">>";
            expression(e->args[1],shift?std::optional<Type>{}:std::optional<Type>{target});
            if(shift&&!e->args[1]->type.integer()) s.fail("E0102","shift count must be an integer",e->args[1]->span);
            if(logical&&target.name!="bool") s.fail("E0102","logical operators require bool",e->span);
            if(!logical&&!(compare&&(op=="=="||op=="!=")&&target.name=="bool")&&!target.integer())
                s.fail("E0102","operator requires integers",e->span);
            e->type=logical||compare?Type{"bool"}:target;
            if(e->args[0]->constant&&e->args[1]->constant) e->constant=fold(op,*e->args[0]->constant,*e->args[1]->constant,target,e->span);
            break;
        }
        }
        if(expected) coerce(e,*expected);
    }
    bool statement(Stmt& st,bool own_scope=true) {
        switch(st.kind) {
        case Stmt::Block: {
            if(own_scope) scopes.emplace_back(); bool returned=false;
            for(auto& child:st.statements) { bool r=statement(*child); returned=returned||r; }
            if(own_scope) scopes.pop_back(); return returned;
        }
        case Stmt::Binding:
            expression(st.expr,st.annotation); st.type=st.expr->type;
            st.symbol=bind(st.name,st.type,st.mutable_binding,st.span); break;
        case Stmt::Expression: expression(st.expr); break;
        case Stmt::Assign: {
            auto b=lookup(st.name,st.span);
            if(!b.mut) s.fail("E0104","cannot assign to immutable binding '"+st.name+"'",st.span);
            st.symbol=b.id; st.type=b.type;
            if(st.op!="=") {
                auto bin=std::make_unique<Expr>(); bin->kind=Expr::Binary; bin->text=st.op.substr(0,st.op.size()-1); bin->span=st.span;
                auto name=std::make_unique<Expr>(); name->kind=Expr::Name; name->text=st.name; name->span=st.span;
                bin->args.push_back(std::move(name)); bin->args.push_back(std::move(st.expr)); st.expr=std::move(bin);
            }
            expression(st.expr,st.type); break;
        }
        case Stmt::Return:
            if(st.expr) expression(st.expr,result);
            else if(result.name!="void") s.fail("E0102","return requires a "+result.name+" value",st.span);
            return true;
        case Stmt::If: {
            expression(st.condition,Type{"bool"}); bool a=statement(*st.body),b=st.otherwise?statement(*st.otherwise):false; return a&&b;
        }
        case Stmt::While: case Stmt::For:
            scopes.emplace_back(); if(st.init) statement(*st.init);
            if(st.condition) expression(st.condition,Type{"bool"});
            ++loops; statement(*st.body); if(st.increment) statement(*st.increment); --loops;
            scopes.pop_back(); break;
        case Stmt::Break: case Stmt::Continue:
            if(!loops) s.fail("E0105","break/continue requires an enclosing loop",st.span); break;
        }
        return false;
    }
public:
    Checker(Program& program,Unit& unit):s(*unit.source),module(unit.module),unit(unit),program(program) {}
    void run(bool executable) {
        for(auto& f:module.functions) {
            if(functions.contains(f.name)) s.fail("E0101","duplicate function '"+f.name+"'",f.span);
            functions[f.name]=&f;
        }
        for(auto& c:module.constants) {
            if(functions.contains(c.name)) s.fail("E0101","constant conflicts with function '"+c.name+"'",c.span);
            expression(c.expr,c.type);
            if(!c.expr->constant) s.fail("E0901","constant requires a scalar constant expression; function evaluation is not implemented",c.span);
            c.symbol=bind(c.name,c.type,false,c.span,c.expr->constant);
        }
        if(executable) {
            auto it=functions.find("main"); if(it==functions.end()) s.fail("E0107","executable requires fn main() or fn main(): i32",{0,0});
            auto& f=*it->second;
            if(!f.parameters.empty()||(f.result.name!="void"&&f.result.name!="i32")) s.fail("E0107","main must take no parameters and return void or i32",f.span);
        }
        for(auto& f:module.functions) {
            scopes.emplace_back(); result=f.result;
            for(auto& p:f.parameters) p.symbol=bind(p.name,p.type,p.mutable_binding,p.span);
            bool returns=statement(*f.body,false);
            if(f.result.name!="void"&&!returns) s.fail("E0108","non-void function must return on every path (loop termination is not inferred)",f.span);
            scopes.pop_back();
        }
    }
};
}
void check(Program& program,bool executable) {
    for(auto& unit:program.units) for(auto& f:unit->module.functions) f.link_name="crn_"+unit->module.name+"."+f.name;
    for(size_t index:program.order) {
        auto& unit=*program.units[index];
        try { Checker(program,unit).run(executable&&index==0); }
        catch(const Stop&) {
            if(index!=0) program.units[0]->source->diagnostics.insert(program.units[0]->source->diagnostics.end(),unit.source->diagnostics.begin(),unit.source->diagnostics.end());
            throw;
        }
    }
}
std::string interface_text(const Module& module) {
    std::ostringstream out; out<<module.name<<'\n';
    for(const auto& c:module.constants) if(c.public_symbol) {
        Wide value=*c.expr->constant; bool negative=value<0; if(negative) value=-value;
        std::string digits; do { digits+=static_cast<char>('0'+value%10); value/=10; } while(value);
        if(negative) digits+='-'; std::reverse(digits.begin(),digits.end());
        out<<"const "<<c.name<<':'<<c.type.name<<'='<<digits<<'\n';
    }
    for(const auto& f:module.functions) if(f.public_symbol) {
        out<<"fn "<<f.name<<'('; for(const auto& p:f.parameters) out<<p.type.name<<','; out<<"):"<<f.result.name<<'\n';
    }
    return out.str();
}
}
