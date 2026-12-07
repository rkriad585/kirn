#include "parser/parser.h"
#include "sema/type.h"

namespace kirn {

Parser::Parser(const std::vector<Token>& toks, DiagEngine& diags)
    : diags_(diags), toks_(toks) {}

namespace {

bool isAugOp(std::string_view s) {
    return s == "+=" || s == "-=" || s == "*=" || s == "/=" || s == "%=" ||
           s == "**=" || s == "//=" || s == "&=" || s == "|=" || s == "^=" ||
           s == "<<=" || s == ">>=" || s == "@=" || s == "?" "?=";
}
bool isCmpTok(std::string_view s) {
    return s == "<" || s == ">" || s == "<=" || s == ">=" || s == "==" ||
           s == "!=" || s == "is" || s == "in";
}

// ---- helpers for class/interface/record desugaring ------------------------

// Deep-clone a type AST (Type has unique_ptr members; no default copy).
ast::TypeP cloneType(const ast::Type* t) {
    if (!t) return nullptr;
    auto c = std::make_unique<ast::Type>();
    c->kind = t->kind;
    c->span = t->span;
    c->name = t->name;
    c->refMut = t->refMut;
    if (t->inner) c->inner = cloneType(t->inner.get());
    for (const auto& g : t->generics) c->generics.push_back(cloneType(g.get()));
    for (const auto& p : t->params) c->params.push_back(cloneType(p.get()));
    if (t->ret) c->ret = cloneType(t->ret.get());
    return c;
}

// Deep-clone a parameter (Param has TypeP/ExprP members, so no default copy).
ast::Param cloneParam(const ast::Param& p) {
    ast::Param c;
    c.name = p.name;
    c.mutable_ = p.mutable_;
    c.variadic = p.variadic;
    c.selfParam = p.selfParam;
    c.span = p.span;
    c.type = p.type ? cloneType(p.type.get()) : nullptr;
    // defaultValue is only used for call defaults on user funcs; the impl
    // delegate carries no defaults, so dropping it is safe.
    c.defaultValue = nullptr;
    return c;
}

// Build `ExprStmt { self.<name>(p1, p2, ...) }` used as the body of a generated
// `impl Interface for Class` method that delegates to the inherent method.
ast::StmtP makeDelegateBody(const std::string& name,
                            const std::vector<ast::Param>& params) {
    auto call = std::make_unique<ast::Expr>();
    call->kind = ast::ExKind::Call;
    auto member = std::make_unique<ast::Expr>();
    member->kind = ast::ExKind::Member;
    auto recv = std::make_unique<ast::Expr>();
    recv->kind = ast::ExKind::Ident;
    recv->text = "self";
    member->lhs = std::move(recv);
    member->text = name;
    call->lhs = std::move(member);
    for (const auto& p : params) {
        if (p.selfParam || p.name == "self") continue;
        auto argExpr = std::make_unique<ast::Expr>();
        argExpr->kind = ast::ExKind::Ident;
        argExpr->text = p.name;
        ast::CallArg arg;
        arg.value = std::move(argExpr);
        call->args.push_back(std::move(arg));
    }
    auto st = std::make_unique<ast::Stmt>();
    st->kind = ast::StKind::ExprStmt;
    st->exprs.push_back(std::move(call));
    return st;
}

} // namespace

// ---------------------------------------------------------------------------
// token utilities
// ---------------------------------------------------------------------------

const Token& Parser::cur(size_t off) const {
    size_t i = idx_ + off;
    if (i >= toks_.size()) i = toks_.size() - 1;      // Eof sentinel
    return toks_[i];
}
bool Parser::at(Tok k, size_t off) const { return cur(off).kind == k; }
bool Parser::atOp(std::string_view op, size_t off) const {
    return cur(off).kind == Tok::Op && cur(off).text == op;
}
bool Parser::atPunct(std::string_view p, size_t off) const {
    return cur(off).kind == Tok::Punct && cur(off).text == p;
}
bool Parser::atIdent(std::string_view word, size_t off) const {
    return cur(off).kind == Tok::Ident && cur(off).text == word;
}
Token Parser::advance() {
    const Token& t = cur();
    if (idx_ + 1 < toks_.size()) ++idx_;
    return t;
}

ast::Span Parser::spanHere() const { return spanOf(cur()); }

ast::Span Parser::spanOf(const Token& t) const {
    ast::Span s{t.line, t.col};
    if (t.endLine || t.endCol) {
        s.endLine = t.endLine;
        s.endCol = t.endCol;
    }
    return s;
}

void Parser::skipNewlines() { while (at(Tok::Newline)) advance(); }

void Parser::syncToStatementEnd() {
    // C-style recovery: skip to the ';' that ends the broken statement,
    // or bail out of the current block at its closing '}'.
    int depth = 0;
    while (!at(Tok::Eof)) {
        if (cur().kind == Tok::Punct) {
            const std::string& x = cur().text;
            if (x == "{" || x == "(" || x == "[") {
                ++depth;
            } else if (x == "}" ) {
                if (depth == 0) { advance(); return; }
                --depth;
            } else if (x == ")" || x == "]") {
                if (depth > 0) --depth;
            } else if (x == ";" && depth == 0) {
                advance();
                return;
            }
        }
        advance();
    }
}

Token Parser::expect(Tok k, const char* what) {
    if (!at(k)) {
        std::string found =
            cur().kind == Tok::Newline ? "newline" : "'" + cur().text + "'";
        diags_.report(cur().line, cur().col,
                      std::string("expected ") + what + ", found " + found);
        throw Abort("expect");
    }
    return advance();
}
Token Parser::expectOp(std::string_view op) {
    if (!atOp(op)) {
        diags_.report(cur().line, cur().col,
                      std::string("expected '") + std::string(op) + "', found '" +
                          cur().text + "'");
        throw Abort("expectop");
    }
    return advance();
}
Token Parser::expectPunct(std::string_view p) {
    if (!atPunct(p)) {
        diags_.report(cur().line, cur().col,
                      std::string("expected '") + std::string(p) + "', found '" +
                          cur().text + "'");
        throw Abort("expectpunct");
    }
    return advance();
}

// ---------------------------------------------------------------------------
// program / dispatch
// ---------------------------------------------------------------------------

std::vector<ast::StmtP> Parser::parseProgram() {
    std::vector<ast::StmtP> out;
    skipNewlines();
    while (!at(Tok::Eof)) {
        if (atPunct("}")) {                             // stray closer: drop
            advance();
            continue;
        }
        try {
            auto s = parseTopOrStmt();
            if (s) out.push_back(std::move(s));
            for (auto& ex : extraTopStmts_) out.push_back(std::move(ex));
            extraTopStmts_.clear();
        } catch (Abort&) {
            extraTopStmts_.clear();
            syncToStatementEnd();
        }
        skipNewlines();
    }
    return out;
}

// Disambiguate `name : Type = value` (annotated immutable binding) from
// `name : <stmt>` (jump label). At bracket depth 0, scanning from the token
// after the colon, we look for a top-level `=` reached via type-ish tokens
// before any statement terminator (`;`, `{`, `}`, or an out-of-block token).
bool Parser::looksLikeTypedBinding() const {
    size_t depth = 0;
    for (size_t off = 2;; ++off) {
        const Token& t = cur(off);
        if (t.kind == Tok::Eof || t.kind == Tok::Newline ||
            t.kind == Tok::Dedent)
            return false;                      // no `=` reached → a label
        if (t.kind == Tok::Punct) {
            if (t.text == ";" || t.text == "{" || t.text == "}")
                return false;                  // statement/block boundary
            if (t.text == "[") { ++depth; continue; }
            if (t.text == "]") { if (depth) --depth; continue; }
            continue;
        }
        if (t.kind == Tok::Op) {
            if (depth == 0 && t.text == "=") return true;
            // Any other operator is either type syntax (`?`, `->`, `*`, `&`)
            // or part of an expression statement after a jump label; both
            // cases keep scanning for the top-level `=`.
            continue;
        }
    }
}

// `with` is a soft/contextual keyword (never reserved): it introduces a
// statement only when the item list is followed by a block `{` or an `as`
// binding at the top level before the statement terminator. Otherwise `with`
// stays an ordinary identifier usable as an expression.
bool Parser::looksLikeWithStmt() const {
    size_t depth = 0;
    for (size_t off = 1;; ++off) {
        const Token& t = cur(off);
        if (t.kind == Tok::Eof || t.kind == Tok::Newline ||
            t.kind == Tok::Dedent)
            return false;
        if (t.kind == Tok::Punct) {
            if (t.text == ";" || t.text == "}" ) return false;
            if (t.text == "{" && depth == 0) return true;
            if (t.text == "(" || t.text == "[") { ++depth; continue; }
            if (t.text == ")" || t.text == "]") { if (depth) --depth; continue; }
            continue;
        }
        if (t.kind == Tok::Ident && depth == 0 && t.text == "as") return true;
    }
}

std::vector<ast::Decorator> Parser::parseDecorators() {
    std::vector<ast::Decorator> out;
    // Attribute/decorator arguments accept Rust-style `name = value` as well as
    // Kirn's `name: value` (POWER_PLAN §1: `@[serde(rename_all = "camelCase")]`,
    // `@retry(attempts = 3)`).
    auto parseArg = [this]() -> ast::CallArg {
        ast::CallArg a;
        if (cur().kind == Tok::Ident && (atPunct(":", 1) || atOp("=", 1))) {
            a.name = advance().text;
            advance();                                  // ':' or '='
        }
        a.value = parseExpr();
        return a;
    };
    while (atOp("@") && !atIdent("comptime", 1)) {
        if (atPunct("[", 1)) {                          // Tier-1: `@[a, b(...)]`
            advance();                                  // '@'
            advance();                                  // '['
            while (!atPunct("]")) {
                if (atPunct(",")) { advance(); continue; }
                ast::Decorator item;
                item.bracket = true;
                item.span = spanHere();
                item.name = expect(Tok::Ident, "attribute name").text;
                if (atPunct("(")) {
                    advance();
                    while (!atPunct(")")) {
                        if (atPunct(",")) { advance(); continue; }
                        item.args.push_back(parseArg());
                        if (atPunct(",")) advance();
                        else break;
                    }
                    expectPunct(")");
                }
                out.push_back(std::move(item));
            }
            expectPunct("]");
            continue;
        }
        ast::Decorator d;                               // Tier-2: `@name(...)`
        d.span = spanHere();
        advance();                                      // '@'
        d.name = expect(Tok::Ident, "decorator name").text;
        if (atPunct("(")) {
            advance();
            while (!atPunct(")")) {
                if (atPunct(",")) { advance(); continue; }
                d.args.push_back(parseArg());
                if (atPunct(",")) advance();
                else break;
            }
            expectPunct(")");
        }
        out.push_back(std::move(d));
    }
    return out;
}

ast::StmtP Parser::parseTopOrStmt() {
    // Declaration attributes / decorators: `@[...]` (Tier-1) and `@name(...)`
    // (Tier-2). `@comptime(...)` is an expression and is left for the
    // expression parser. Disambiguated by position: a leading `@` here is
    // always a decorator list (POWER_PLAN §1).
    if (atOp("@") && !atIdent("comptime", 1)) {
        auto decs = parseDecorators();
        if (at(Tok::ForeignRaw)) {
            auto s = std::make_unique<ast::Stmt>();
            s->kind = ast::StKind::Import;
            s->span = spanHere();
            s->foreignImport = true;
            s->foreignEmbed = true;
            for (const auto& d : decs) {
                if (d.name != "embed" || d.args.empty() || !d.args[0].value) continue;
                if (d.args[0].value->kind == ast::ExKind::Ident)
                    s->foreignLang = d.args[0].value->text;
                else if (d.args[0].value->kind == ast::ExKind::Str)
                    s->foreignLang = d.args[0].value->text;
            }
            if (s->foreignLang.empty()) {
                diags_.report(s->span.line, s->span.col,
                              "@[embed(lang)] requires a language tag");
                throw Abort("embed-language");
            }
            s->foreignSource = advance().text;
            if (atPunct(";")) advance();
            s->decorators = std::move(decs);
            return s;
        }
        auto s = parseTopOrStmt();
        for (auto& d : decs) {
            if (s->kind == ast::StKind::FuncDef && s->externDef && d.name == "extern") {
                if (d.args.size() >= 1 && d.args[0].value &&
                    d.args[0].value->kind == ast::ExKind::Str)
                    s->externLibrary = d.args[0].value->text;
                if (d.args.size() >= 2 && d.args[1].value &&
                    d.args[1].value->kind == ast::ExKind::Str)
                    s->externSymbol = d.args[1].value->text;
            }
            s->decorators.push_back(std::move(d));
        }
        return s;
    }
    // labeled loop:  label: while ...  |  label: for ...
    if (cur().kind == Tok::Ident && atPunct(":", 1) &&
        (atIdent("while", 2) || atIdent("for", 2))) {
        std::string lbl = advance().text;
        advance();                                      // ':'
        auto s = parseCompound();
        s->label = lbl;
        return s;
    }
    // jump label:  label: <stmt>   (goto target; a label is a marker whose
    // body is the labeled statement)
    //
    // Disambiguation: `name : Type = value` is an annotated immutable binding
    // (see parseSimpleStmt). A jump label is `name : <stmt>`. Both start with
    // an identifier and a colon. Rule: if after the colon we find a type-ish
    // sequence that is terminated by `=` at the top level (before any statement
    // terminator), it is a typed declaration, not a label.
    if (cur().kind == Tok::Ident && atPunct(":", 1) &&
        !looksLikeTypedBinding()) {
        auto s = std::make_unique<ast::Stmt>();
        s->kind = ast::StKind::Label;
        s->label = advance().text;
        s->span = spanHere();
        advance();                                      // ':'
        s->body.push_back(parseTopOrStmt());
        return s;
    }
    if (atIdent("infix")) {
        advance();
        if (!atIdent("fn")) {
            diags_.report(cur().line, cur().col,
                          "expected 'fn' after 'infix'");
            throw Abort("infix");
        }
        auto s = parseFnDecl(false);
        s->isInfix = true;
        infixNames_.insert(s->name);
        return s;
    }
    if (atIdent("fn") || atIdent("async")) return parseFnDecl(false);
    if (atIdent("type")) return parseTypeAlias(false);

    if (atIdent("pr")) {
        advance();
        if (atIdent("fn") || atIdent("async")) {
            auto s = parseFnDecl(false);
            s->privateDecl = true;
            return s;
        }
        if (atIdent("struct")) { auto s = parseStructDef(); s->privateDecl = true; return s; }
        if (atIdent("class"))  { auto s = parseClassDef(false); s->privateDecl = true; return s; }
        if (atIdent("interface")) { auto s = parseInterfaceDef(false); s->privateDecl = true; return s; }
        if (atIdent("record")) { auto s = parseRecordDef(false); s->privateDecl = true; return s; }
        if (atIdent("enum"))   { auto s = parseEnumDef(); s->privateDecl = true; return s; }
        if (atIdent("trait"))  { auto s = parseTraitDef(); s->privateDecl = true; return s; }
        if (atIdent("const"))  { advance(); auto s = finishConstDecl(); s->privateDecl = true; return s; }
        diags_.report(cur().line, cur().col,
                      "'pr' must precede fn/struct/class/interface/record/enum/trait/const");
        throw Abort("pr");
    }
    if (atIdent("pub")) {
        advance();
        if (atIdent("infix")) {
            advance();
            if (!atIdent("fn")) {
                diags_.report(cur().line, cur().col,
                              "expected 'fn' after 'pub infix'");
                throw Abort("pub-infix");
            }
            auto s = parseFnDecl(true);
            s->isInfix = true;
            infixNames_.insert(s->name);
            return s;
        }
        if (atIdent("fn") || atIdent("async")) return parseFnDecl(true);  // `pub fn`
        if (atIdent("type")) return parseTypeAlias(true);
        if (atIdent("struct")) { auto s = parseStructDef(); s->pub = true; return s; }
        if (atIdent("class"))  return parseClassDef(true);
        if (atIdent("interface")) return parseInterfaceDef(true);
        if (atIdent("record")) return parseRecordDef(true);
        if (atIdent("enum"))   { auto s = parseEnumDef();   s->pub = true; return s; }
        if (atIdent("trait"))  { auto s = parseTraitDef();  s->pub = true; return s; }
        if (atIdent("const") && atIdent("fn", 1)) {
            advance();                                  // 'const'
            auto s = parseFuncDef(false);
            s->isConstFn = true;
            s->pub = true;
            return s;
        }
        if (atIdent("const")) { advance(); auto s = finishConstDecl(); s->pub = true; return s; }
        diags_.report(cur().line, cur().col,
                      "'pub' must precede fn/struct/class/interface/record/enum/trait/const");
        throw Abort("pub");
    }
    if (atIdent("extern") && atIdent("fn", 1)) {
        advance();
        auto s = parseFuncDef(false, false);
        s->externDef = true;
        for (const auto& d : s->decorators) {
            if (d.name != "extern") continue;
            if (d.args.size() >= 1 && d.args[0].value &&
                d.args[0].value->kind == ast::ExKind::Str)
                s->externLibrary = d.args[0].value->text;
            if (d.args.size() >= 2 && d.args[1].value &&
                d.args[1].value->kind == ast::ExKind::Str)
                s->externSymbol = d.args[1].value->text;
        }
        expectPunct(";");                               // extern decls end with ';'
        return s;
    }
    if (atIdent("struct")) return parseStructDef();
    if (atIdent("type")) return parseTypeAlias(false);
    if (atIdent("class")) return parseClassDef(false);
    if (atIdent("interface")) return parseInterfaceDef(false);
    if (atIdent("record")) return parseRecordDef(false);
    if (atIdent("enum")) return parseEnumDef();
    if (atIdent("trait")) return parseTraitDef();
    if (atIdent("impl")) return parseImplDef();
    if (atIdent("use")) {
        advance();
        if (cur().kind == Tok::Ident && cur(1).kind == Tok::ForeignRaw) {
            auto s = std::make_unique<ast::Stmt>();
            s->kind = ast::StKind::Import;
            s->span = spanHere();
            s->foreignImport = true;
            s->foreignEmbed = true;
            s->foreignLang = advance().text;
            s->foreignSource = advance().text;
            if (atPunct(";")) advance();
            return s;
        }
        if (atIdent("import")) return parseForeignImport(false);
        if (atIdent("from")) return parseForeignImport(true);
        diags_.report(cur().line, cur().col,
                      "expected 'import' or 'from' after 'use'");
        throw Abort("use");
    }
    if (atIdent("import") || atIdent("from")) return parseImport(atIdent("from"), false);
    if (atIdent("export")) return parseImport(false, true);
        if (atIdent("const") && atIdent("fn", 1)) {
            advance();                                  // 'const'
            auto s = parseFuncDef(false);
            s->isConstFn = true;
            return s;
        }
        if (atIdent("const")) { advance(); return finishConstDecl(); }
    if (atIdent("try") && atPunct("{", 1)) return parseCompound();
    if (atIdent("with") && looksLikeWithStmt()) return parseWithStmt();
    if (atIdent("if") || atIdent("unless") || atIdent("while") ||
        atIdent("until") || atIdent("for") || atIdent("each") ||
        (atIdent("loop") &&
         (atPunct("{", 1) ||
          (cur(1).kind == Tok::Ident && atPunct(":", 2) && atPunct("{", 3)))) ||
        (atIdent("once") && atPunct("{", 1)) ||
        (atIdent("repeat") && atPunct("{", 1)) ||
        atIdent("match") || atIdent("when") || atIdent("select") || atIdent("unsafe") ||
        (atIdent("do") && atPunct("{", 1)) ||
        (atIdent("gather") && atPunct("{", 1)))
        return parseCompound();
    if (atIdent("gather")) {
        // `gather <expr>,` — append an item to the enclosing worklist.
        // Terminated by ',' (not ';'), so handled here (parseSimple adds ';').
        advance();
        auto s = std::make_unique<ast::Stmt>();
        s->kind = ast::StKind::GatherStmt;
        s->span = spanHere();
        s->exprs.push_back(parseExpr());
        expectPunct(",");
        return s;
    }
    if (atIdent("comptime") && atPunct("{", 1)) {
        // `comptime { ... }` — compile-time-only block, evaluated by the checker.
        auto sp = spanHere();
        advance();                                      // 'comptime'
        auto s = std::make_unique<ast::Stmt>();
        s->kind = ast::StKind::ComptimeBlock;
        s->span = sp;
        s->body = parseBlock();
        endBlock();
        return s;
    }
    return parseSimple();
}

// ---------------------------------------------------------------------------
// declarations
// ---------------------------------------------------------------------------

std::vector<ast::TypeParam> Parser::parseTypeParams() {
    std::vector<ast::TypeParam> out;
    expectPunct("[");
    while (!atPunct("]")) {
        auto nameTok = expect(Tok::Ident, "type parameter name");
        ast::TypeParam tp;
        tp.name = nameTok.text;
        if (atIdent("is")) { advance(); tp.bound = parseType(); }
        if (atOp("=")) { advance(); tp.def = parseType(); }
        out.push_back(std::move(tp));
        if (atPunct(",")) advance();
        else break;
    }
    expectPunct("]");
    return out;
}

std::vector<ast::Param> Parser::parseParamList() {
    std::vector<ast::Param> out;
    expectPunct("(");
    while (!atPunct(")")) {
        if (atPunct(",")) { advance(); continue; }
        if ((cur().kind == Tok::Op && cur().text == "..") ||
            (cur().kind == Tok::Punct && cur().text == ".")) {
            while ((cur().kind == Tok::Op || cur().kind == Tok::Punct) &&
                   (cur().text == ".." || cur().text == "."))
                advance();                              // C '...' ellipsis
            ast::Param p;
            p.span = spanHere();
            p.variadic = true;
            out.push_back(std::move(p));
            break;
        }
        ast::Param p;
        p.span = spanHere();
        if (atIdent("self")) {
            advance();
            p.selfParam = true;
            p.name = "self";
            if (atPunct(":")) { advance(); p.type = parseType(); }
            out.push_back(std::move(p));
        } else if (atOp("*")) {
            advance();
            p.variadic = true;
            p.name = expect(Tok::Ident, "parameter name").text;
            if (atPunct(":")) { advance(); p.type = parseType(); }
            out.push_back(std::move(p));
        } else {
            if ((atIdent("var") || atIdent("mut") || atIdent("immut")) &&
                cur(1).kind == Tok::Ident && !isKeyword(cur(1).text)) {
                bool wasMut = atIdent("var") || atIdent("mut");
                advance();
                p.mutable_ = wasMut;
            }
            p.name = expect(Tok::Ident, "parameter name").text;
            if (atPunct(":")) { advance(); p.type = parseType(); }
            if (atOp("=")) { advance(); p.defaultValue = parseExpr(); }
            out.push_back(std::move(p));
        }
        if (atPunct(",")) advance();
        else break;
    }
    expectPunct(")");
    return out;
}

ast::StmtP Parser::parseFnDecl(bool pub, bool allowBody) {
    bool isAsync = false;
    if (atIdent("async")) {
        isAsync = true;
        advance();
        if (!atIdent("fn")) {
            diags_.report(cur().line, cur().col, "expected 'fn' after 'async'");
            throw Abort("asyncfn");
        }
    }
    auto s = parseFuncDef(pub, allowBody);
    s->isAsync = isAsync;
    return s;
}

ast::StmtP Parser::parseFuncDef(bool pub, bool allowBody) {
    auto s = std::make_unique<ast::Stmt>();
    s->kind = ast::StKind::FuncDef;
    s->pub = pub;
    advance();                                          // fn
    auto nameTok = expect(Tok::Ident, "function name");
    s->name = nameTok.text;
    s->span = spanOf(nameTok);
    if (atPunct("[")) s->typeParams = parseTypeParams();
    s->params = parseParamList();
    // A function must always state its return type. The ordinary
    // "returns nothing" case is `-> none`; there is no implicit unit return.
    if (!atOp("->")) {
        diags_.report(cur().line, cur().col,
                      std::string("function '") + s->name +
                          "' is missing a return type; write '-> none' for one that returns nothing");
        throw Abort("fn");
    }
    advance();
    s->ret = parseType();
    if (allowBody) {
        s->body = parseBlock();
        endBlock();
    }
    return s;
}

ast::StmtP Parser::parseStructDef() {
    auto s = std::make_unique<ast::Stmt>();
    s->kind = ast::StKind::StructDef;
    s->span = spanHere();
    advance();
    s->name = expect(Tok::Ident, "struct name").text;
    if (atPunct("[")) s->typeParams = parseTypeParams();
    expectPunct("{");

    for (;;) {                                          // fields then methods
        if (atPunct("}")) { advance(); break; }
        if (at(Tok::Eof)) {
            diags_.report(cur().line, cur().col,
                          "unexpected end of file inside struct body");
            throw Abort("structeof");
        }
        auto decs = parseDecorators();
        if (atIdent("fn") || atIdent("async")) {
            auto m = parseFnDecl(false);
            for (auto& d : decs) m->decorators.push_back(std::move(d));
            s->body.push_back(std::move(m));
            continue;
        }
        ast::FieldDecl f;
        f.span = spanHere();
        if (atIdent("weak")) { advance(); f.weak = true; }
        if ((atIdent("var") || atIdent("mut") || atIdent("immut")) &&
            cur(1).kind == Tok::Ident && !isKeyword(cur(1).text)) {
            bool wasMut = atIdent("var") || atIdent("mut");
            advance();
            f.mutable_ = wasMut;
        }
        if (atIdent("pub")) { advance(); f.pub = true; }
        f.name = expect(Tok::Ident, "field name").text;
        expectPunct(":");
        f.type = parseType();
        if (atOp("=")) { advance(); f.defaultValue = parseExpr(); }
        expectPunct(";");                               // fields end with ';'
        f.decorators = std::move(decs);
        s->fields.push_back(std::move(f));
    }
    return s;
}

ast::StmtP Parser::parseTypeAlias(bool pub) {
    auto s = std::make_unique<ast::Stmt>();
    s->kind = ast::StKind::TypeAlias;
    s->pub = pub;
    s->span = spanHere();
    advance();                                      // type
    s->name = expect(Tok::Ident, "type alias name").text;
    if (atPunct("[")) s->typeParams = parseTypeParams();
    expectOp("=");
    s->aliasType = parseType();
    expectPunct(";");
    return s;
}

// `class Name { fields; methods }`  (== Rust-style struct + inherent impl)
//   desugars to a StructDef whose fields stay in `struct` and whose methods are
//   relocated into `impl` nodes. The runtime's method resolution falls back to
//   trait impls (runtime.cpp invokeMethod), so both `x.method()` and
//   interface-object dispatch resolve the same methods. This is semantics-
//   preserving and needs no new VM/runtime support.
//
//   class Name implements IfaceA, IfaceB { ... }   -> struct Name + impl IfaceA +
//                                                     impl IfaceB (methods shared).
//   `extends` (single inheritance / virtual dispatch) is reserved (Phase-2 tail):
//   reported here so the syntax is rejected loudly rather than silently ignored.
ast::StmtP Parser::parseClassDef(bool pub) {
    auto s = std::make_unique<ast::Stmt>();
    s->kind = ast::StKind::StructDef;                  // facade over a struct
    s->pub = pub;
    s->span = spanHere();
    advance();                                          // class | pub class
    s->name = expect(Tok::Ident, "class name").text;
    if (atPunct("[")) s->typeParams = parseTypeParams();

    // Base class (single inheritance). Only one base allowed; additional bases
    // are reported as a clear error. Chainable: `class A extends B extends C`.
    if (atIdent("extends")) {
        advance();
        s->baseName = expect(Tok::Ident, "base class name").text;
        if (atIdent("extends")) {
            diags_.report(cur().line, cur().col,
                          s->baseName +
                              " already extends a base; Kirn supports single "
                              "inheritance (one base) plus structural "
                              "'implements' interfaces");
            throw Abort("extendsmulti");
        }
    }

    std::vector<std::string> ifaces;
    if (atIdent("implements")) {
        advance();
        for (;;) {
            auto nm = expect(Tok::Ident, "interface name").text;
            ifaces.push_back(nm);
            if (atPunct(",")) { advance(); continue; }
            break;
        }
    }

    expectPunct("{");
    std::vector<ast::StmtP> methods;
    for (;;) {
        if (atPunct("}")) { advance(); break; }
        if (at(Tok::Eof)) {
            diags_.report(cur().line, cur().col,
                          "unexpected end of file inside class body");
            throw Abort("classeof");
        }
        auto decs = parseDecorators();
        if (atIdent("fn") || atIdent("async")) {
            auto m = parseFnDecl(false);
            for (auto& d : decs) m->decorators.push_back(std::move(d));
            methods.push_back(std::move(m));
            continue;
        }
        ast::FieldDecl f;
        f.span = spanHere();
        if (atIdent("weak")) { advance(); f.weak = true; }
        if ((atIdent("var") || atIdent("mut") || atIdent("immut")) &&
            cur(1).kind == Tok::Ident && !isKeyword(cur(1).text)) {
            bool wasMut = atIdent("var") || atIdent("mut");
            advance();
            f.mutable_ = wasMut;
        }
        if (atIdent("pub")) { advance(); f.pub = true; }
        f.name = expect(Tok::Ident, "field name").text;
        expectPunct(":");
        f.type = parseType();
        if (atOp("=")) { advance(); f.defaultValue = parseExpr(); }
        expectPunct(";");                               // fields end with ';'
        f.decorators = std::move(decs);
        s->fields.push_back(std::move(f));
    }
    // Methods stay inherent (direct `x.method()` finds them first at runtime).
    s->body = std::move(methods);
    // `class X implements I` also publishes each interface conformance as an
    // `impl I for X` whose methods delegate to the inherent method via `self`
    // (the runtime resolves `self.method` to the inherent one, so no recursion).
    for (const auto& iface : ifaces) {
        auto im = std::make_unique<ast::Stmt>();
        im->kind = ast::StKind::ImplDef;
        im->span = s->span;
        im->implTrait = ast::Type::makeName(iface, s->span);
        im->implType = ast::Type::makeName(s->name, s->span);
        for (const auto& m : s->body) {
            if (m->kind != ast::StKind::FuncDef) continue;
            auto del = std::make_unique<ast::Stmt>();
            del->kind = ast::StKind::FuncDef;
            del->name = m->name;
            for (const auto& p : m->params) del->params.push_back(cloneParam(p));
            del->ret = m->ret ? cloneType(m->ret.get()) : nullptr;
            del->body.push_back(makeDelegateBody(m->name, del->params));
            im->body.push_back(std::move(del));
        }
        extraTopStmts_.push_back(std::move(im));
    }
    return s;
}

// `interface Name { method(s): sig; }`  (Go-style structural bound)
//   desugars to a TraitDef with signature-only methods.
ast::StmtP Parser::parseInterfaceDef(bool pub) {
    auto s = std::make_unique<ast::Stmt>();
    s->kind = ast::StKind::TraitDef;
    s->pub = pub;
    s->span = spanHere();
    advance();                                          // interface
    s->name = expect(Tok::Ident, "interface name").text;
    if (atPunct("[")) s->typeParams = parseTypeParams();
    expectPunct("{");
    for (;;) {
        if (atPunct("}")) { advance(); break; }
        if (at(Tok::Eof)) {
            diags_.report(cur().line, cur().col,
                          "unexpected end of file inside interface body");
            throw Abort("ifaceeof");
        }
        if (atIdent("fn")) {
            // signature-only (no body): consume `fn`, name, params, ret, ';'
            advance();
            auto nameTok = expect(Tok::Ident, "method name");
            auto params = parseParamList();
            ast::TypeP ret;
            if (atOp("->")) { advance(); ret = parseType(); }
            ast::TraitMethodSig sig;
            sig.name = nameTok.text;
            sig.params = std::move(params);
            sig.ret = std::move(ret);
            sig.span = spanOf(nameTok);
            s->sigs.push_back(std::move(sig));
            expectPunct(";");
            continue;
        }
        diags_.report(cur().line, cur().col,
                      "expected a method signature in interface body");
        throw Abort("ifacesig");
    }
    return s;
}

// `record Name(f: T, g: U = d) { }`  (immutable value type)
//   Desugars to a StructDef of fields; equality/repr use the value semantics that
//   the runtime already provides for structs (Phase-2 tail adds a full structural
//   `==`/sort order, mirroring `record` in C#/Java).
ast::StmtP Parser::parseRecordDef(bool pub) {
    auto s = std::make_unique<ast::Stmt>();
    s->kind = ast::StKind::StructDef;
    s->pub = pub;
    s->span = spanHere();
    advance();                                          // record'
    s->name = expect(Tok::Ident, "record name").text;
    if (atPunct("[")) s->typeParams = parseTypeParams();
    expectPunct("(");
    while (!atPunct(")")) {
        ast::FieldDecl f;
        f.span = spanHere();
        if ((atIdent("var") || atIdent("mut") || atIdent("immut")) &&
            cur(1).kind == Tok::Ident && !isKeyword(cur(1).text)) {
            bool wasMut = atIdent("var") || atIdent("mut");
            advance();
            f.mutable_ = wasMut;
        }
        f.name = expect(Tok::Ident, "field name").text;
        expectPunct(":");
        f.type = parseType();
        if (atOp("=")) { advance(); f.defaultValue = parseExpr(); }
        s->fields.push_back(std::move(f));
        if (atPunct(",")) { advance(); continue; }
        break;
    }
    expectPunct(")");
    if (atPunct("{")) { parseBlock(); endBlock(); }     // optional empty body
    return s;
}

std::vector<ast::Variant> Parser::parseVariants() {
    std::vector<ast::Variant> out;
    for (;;) {
        if (atPunct("}") || at(Tok::Eof)) break;
        if (atPunct(",")) { advance(); continue; }      // trailing comma
        if (atPunct(";")) { advance(); continue; }      // semicolon separator
        ast::Variant v;
        v.span = spanHere();
        v.decorators = parseDecorators();               // `@[error("…")]`
        v.name = expect(Tok::Ident, "variant name").text;
        if (atPunct("(")) {
            advance();
            while (!atPunct(")")) {
                if (atPunct(",")) { advance(); continue; }
                ast::VariantPayload pl;
                pl.decorators = parseDecorators();      // `@[from]`
                pl.name = expect(Tok::Ident, "payload name").text;
                expectPunct(":");
                pl.type = parseType();
                v.payload.push_back(std::move(pl));
                if (atPunct(",")) advance();
                else break;
            }
            expectPunct(")");
        }
        out.push_back(std::move(v));
    }
    return out;
}

ast::StmtP Parser::parseEnumDef() {
    auto s = std::make_unique<ast::Stmt>();
    s->kind = ast::StKind::EnumDef;
    s->span = spanHere();
    advance();
    s->name = expect(Tok::Ident, "enum name").text;
    if (atPunct("[")) s->typeParams = parseTypeParams();
    expectPunct("{");
    s->variants = parseVariants();
    expectPunct("}");
    return s;
}

ast::StmtP Parser::parseTraitDef() {
    auto s = std::make_unique<ast::Stmt>();
    s->kind = ast::StKind::TraitDef;
    s->span = spanHere();
    advance();
    s->name = expect(Tok::Ident, "trait name").text;
    if (atPunct("[")) s->typeParams = parseTypeParams();
    expectPunct("{");

    for (;;) {
        if (atPunct("}")) { advance(); break; }
        if (at(Tok::Eof)) {
            diags_.report(cur().line, cur().col,
                          "unexpected end of file inside trait body");
            throw Abort("traiteof");
        }
        size_t startIdx = idx_;
        bool isAsync = false;
        if (atIdent("async")) {
            isAsync = true;
            advance();
        }
        expect(Tok::Ident, "'fn'");                    // consumes 'fn'
        auto nameTok = expect(Tok::Ident, "method name");
        bool hasBody = false;
        {
            // scan past optional generics/params/ret: '{' = default body,
            // ';' = signature-only
            size_t j = idx_;
            int depth = 0;
            for (; j < toks_.size(); ++j) {
                const Token& t = toks_[j];
                if (t.kind == Tok::Eof) break;
                if (t.kind == Tok::Punct) {
                    if (t.text == "(" || t.text == "[") ++depth;
                    else if (t.text == ")" || t.text == "]") --depth;
                    else if (depth == 0 && t.text == "{") { hasBody = true; break; }
                    else if (depth == 0 && t.text == ";") break;
                }
            }
        }
        if (hasBody) {                                  // default body
            idx_ = startIdx;
            s->body.push_back(parseFnDecl(false, true));
        } else {                                        // signature-only
            if (atPunct("[")) parseTypeParams();
            auto params = parseParamList();
            ast::TypeP ret;
            if (atOp("->")) { advance(); ret = parseType(); }
            ast::TraitMethodSig sig;
            sig.name = nameTok.text;
            sig.params = std::move(params);
            sig.ret = std::move(ret);
            sig.isAsync = isAsync;
            sig.span = spanOf(nameTok);
            s->sigs.push_back(std::move(sig));
            expectPunct(";");                           // sigs end with ';'
        }
    }
    return s;
}

ast::StmtP Parser::parseImplDef() {
    auto s = std::make_unique<ast::Stmt>();
    s->kind = ast::StKind::ImplDef;
    s->span = spanHere();
    advance();                                          // impl
    if (atPunct("[")) parseTypeParams();
    s->implTrait = parseType();
    if (!atIdent("for")) {
        diags_.report(cur().line, cur().col, "expected 'for' in impl header");
        throw Abort("implfor");
    }
    advance();
    s->implType = parseType();
    s->body = parseBlock();
    endBlock();
    return s;
}

ast::StmtP Parser::finishConstDecl() {
    auto s = std::make_unique<ast::Stmt>();
    s->kind = ast::StKind::ConstDecl;
    s->span = spanHere();
    auto idTok = expect(Tok::Ident, "constant name");
    s->target = std::make_unique<ast::Expr>();
    s->target->kind = ast::ExKind::Ident;
    s->target->text = idTok.text;
    s->target->span = spanOf(idTok);
    if (atPunct(":")) { advance(); s->declType = parseType(); }
    expectOp("=");
    s->value = parseExpr();
    expectPunct(";");
    return s;
}

ast::StmtP Parser::parseImport(bool from, bool exportKw) {
    auto s = std::make_unique<ast::Stmt>();
    s->kind = ast::StKind::Import;
    s->span = spanHere();
    if (exportKw) advance();

    auto dottedName = [&]() {
        // quoted module path (Go style): import "github.com/user/repo"
        if (cur().kind == Tok::StrNormal || cur().kind == Tok::StrRaw) {
            s->moduleName = advance().text;
            return;
        }
        for (;;) {
            if (cur().kind == Tok::Ident && !atIdent("as") && !atIdent("import")) {
                s->moduleName += advance().text;
            } else if (atPunct(".")) {
                s->moduleName += advance().text;
            } else if (atPunct("/")) {
                s->moduleName += advance().text;
            } else {
                break;
            }
        }
    };

    if (from || (s->moduleName.empty() && exportKw && atIdent("from"))) {
        // handled below uniformly
    }
    if (atIdent("from")) {
        advance();
        s->fromImport = true;
        dottedName();
        if (!atIdent("import")) {
            diags_.report(cur().line, cur().col, "expected 'import' in from-import");
            throw Abort("fromimp");
        }
        advance();
        if (atOp("*")) { advance(); s->starImport = true; expectPunct(";"); return s; }
        for (;;) {
            auto n = expect(Tok::Ident, "imported name");
            ast::Stmt::ImportItem it{n.text, {}};
            if (atIdent("as")) { advance(); it.alias = expect(Tok::Ident, "alias").text; }
            s->importItems.push_back(std::move(it));
            if (atPunct(",")) { advance(); continue; }
            break;
        }
        expectPunct(";");
        return s;
    }

    expect(Tok::Ident, "'import'");                     // consume 'import'
    dottedName();
    if (atIdent("as")) { advance(); s->importAlias = expect(Tok::Ident, "alias").text; }
    expectPunct(";");
    return s;
}

ast::StmtP Parser::parseForeignImport(bool from) {
    auto s = std::make_unique<ast::Stmt>();
    s->kind = ast::StKind::Import;
    s->span = spanHere();
    if (from) {
        advance(); // from
        s->fromImport = true;
    } else {
        advance(); // import
    }
    auto lang = expect(Tok::Ident, "foreign language tag");
    expectPunct(":");
    s->foreignImport = true;
    s->foreignLang = lang.text;
    while ((cur().kind == Tok::Ident && !(from && atIdent("import")) &&
            !(atIdent("as"))) ||
           atPunct(".") || atPunct("/")) {
        if (cur().kind == Tok::Ident) s->moduleName += advance().text;
        else s->moduleName += advance().text;
    }
    if (s->moduleName.empty()) {
        diags_.report(cur().line, cur().col, "expected foreign module name");
        throw Abort("foreign-module");
    }
    if (!from && atIdent("as")) {
        advance();
        s->importAlias = expect(Tok::Ident, "foreign alias").text;
    }
    if (from) {
        if (!atIdent("import")) {
            diags_.report(cur().line, cur().col, "expected 'import' in foreign from-import");
            throw Abort("foreign-from");
        }
        advance();
        if (atOp("*")) {
            advance();
            s->starImport = true;
        } else {
            for (;;) {
                auto n = expect(Tok::Ident, "foreign imported name");
                ast::Stmt::ImportItem it{n.text, {}};
                if (atIdent("as")) {
                    advance();
                    it.alias = expect(Tok::Ident, "foreign alias").text;
                }
                s->importItems.push_back(std::move(it));
                if (!atPunct(",")) break;
                advance();
            }
        }
    }
    expectPunct(";");
    return s;
}

// ---------------------------------------------------------------------------
// blocks & compound statements
// ---------------------------------------------------------------------------

std::vector<ast::StmtP> Parser::parseBlock() {
    if (++blockDepth_ > kMaxNestingDepth) {
        --blockDepth_;
        diags_.report(cur().line, cur().col,
                      "nesting too deep (maximum parser block depth is 512)");
        throw Abort("block-depth");
    }
    struct BlockDepthGuard {
        size_t& depth;
        ~BlockDepthGuard() { --depth; }
    } depthGuard{blockDepth_};
    expectPunct("{");
    std::vector<ast::StmtP> body;
    for (;;) {
        if (atPunct("}")) break;                        // caller consumes via endBlock
        if (at(Tok::Eof)) {
            diags_.report(cur().line, cur().col,
                          "unexpected end of file inside block (missing '}')");
            throw Abort("blockeof");
        }
        try {
            body.push_back(parseTopOrStmt());
            for (auto& ex : extraTopStmts_) body.push_back(std::move(ex));
            extraTopStmts_.clear();
        } catch (Abort&) {
            extraTopStmts_.clear();
            syncToStatementEnd();
        }
    }
    return body;
}

void Parser::endBlock() {
    if (atPunct("}")) advance();
}

ast::StmtP Parser::parseIfChain() {
    ast::Span sp = spanHere();
    advance();                                          // if | elif

    // M3: `if var PAT = EXPR { ... } [else { ... }]` — pattern-condition
    // narrowing. Desugared to the equivalent `match` with a final wildcard arm,
    // so the checker, both execution engines, the IR and the dumper reuse the
    // existing pattern machinery with no new statement kind. (`Some(n)` in the
    // plan example is Kotlin spelling; Kirn patterns are `ok(v)`, `none`, `_`,
    // enum/struct patterns, etc.)
    if (atIdent("var") || atIdent("mut") || atIdent("immut")) {
        advance();                                      // var
        ast::PatP pat = parsePattern();
        if (!atOp("=")) {
            diags_.report(cur().line, cur().col,
                          "expected '=' after 'if var' pattern");
            throw Abort("ifvar");
        }
        advance();                                      // =
        auto m = std::make_unique<ast::Stmt>();
        m->kind = ast::StKind::Match;
        m->span = sp;
        m->exprs.push_back(parseExpr());                // subject

        ast::MatchArm thenArm;
        thenArm.pat = std::move(pat);
        thenArm.body = parseBlock();
        endBlock();
        m->arms.push_back(std::move(thenArm));

        // The fall-through arm holds the `else` body (possibly a nested
        // `else if` chain); with no else it stays empty.
        ast::MatchArm elseArm;
        auto wp = std::make_unique<ast::Pat>();
        wp->kind = ast::PatKind::Wild;
        wp->span = sp;
        elseArm.pat = std::move(wp);
        if (atIdent("elif") || atIdent("else")) {
            if (atIdent("elif")) {
                elseArm.body.push_back(parseIfChain());
            } else {
                advance();                              // else
                if (atIdent("if")) {
                    elseArm.body.push_back(parseIfChain());
                } else {
                    elseArm.body = parseBlock();
                    endBlock();
                }
            }
        }
        m->arms.push_back(std::move(elseArm));
        return m;
    }

    auto s = std::make_unique<ast::Stmt>();
    s->kind = ast::StKind::If;
    s->span = sp;
    s->exprs.push_back(parseExpr());                    // condition in exprs[0]
    s->body = parseBlock();
    endBlock();

    if (atIdent("elif") || atIdent("else")) {
        if (atIdent("elif")) {
            s->elseBody.push_back(parseIfChain());      // legacy alias
            return s;
        }
        advance();                                      // else
        if (atIdent("if")) {                            // else-if chain
            s->elseBody.push_back(parseIfChain());
            return s;
        }
        s->elseBody = parseBlock();
        endBlock();
    }
    return s;
}

// with e1 [as n1], e2 [as n2] { body }
//
// Context-manager statement. Items are evaluated left to right, each `enter`
// called in order, the body runs, and each `exit` runs in reverse order (on
// normal completion and on a raised error; an `exit` returning `true`
// suppresses the error). `with` is a soft keyword; the dispatcher only treats
// it as a statement when `looksLikeWithStmt()` holds.
ast::StmtP Parser::parseWithStmt() {
    auto s = std::make_unique<ast::Stmt>();
    s->kind = ast::StKind::With;
    s->span = spanHere();
    advance();                                          // 'with'
    for (;;) {
        // `as` is also the cast operator, so `with e as n` parses as a cast.
        // At the top level of an item (not inside parens) that cast IS the
        // binding: unwrap it back into (expr, name).
        ast::ExprP item = parseExpr();
        std::string name;
        while (item && item->kind == ast::ExKind::Cast && !item->paren &&
               item->newType && item->newType->kind == ast::TyKind::Name &&
               item->newType->generics.empty() && item->lhs) {
            name = item->newType->name;
            item = std::move(item->lhs);
        }
        s->exprs.push_back(std::move(item));
        s->withNames.push_back(std::move(name));
        if (atPunct(",")) { advance(); continue; }
        break;
    }
    s->body = parseBlock();
    endBlock();
    return s;
}

ast::StmtP Parser::parseCompound() {
    auto s = std::make_unique<ast::Stmt>();
    s->span = spanHere();

    auto negate = [](ast::ExprP cond, ast::Span sp) {
        auto n = std::make_unique<ast::Expr>();
        n->kind = ast::ExKind::Unary;
        n->span = sp;
        n->op = "not";
        n->rhs = std::move(cond);
        return n;
    };

    if (atIdent("if")) return parseIfChain();
    // English-friendly soft aliases. They are recognized only at compound
    // statement start, so ordinary bindings named `unless`, `until`, or `each`
    // remain valid identifiers everywhere else.
    if (atIdent("unless")) {
        advance();
        s->kind = ast::StKind::If;
        s->exprs.push_back(negate(parseExpr(), s->span));
        s->body = parseBlock();
        endBlock();
        return s;
    }
    if (atIdent("until")) {
        advance();
        s->kind = ast::StKind::While;
        s->exprs.push_back(negate(parseExpr(), s->span));
        s->body = parseBlock();
        endBlock();
        return s;
    }
    if (atIdent("loop")) {
        advance();
        s->kind = ast::StKind::While;
        // `loop { ... }` is the readable spelling of `while true`.
        auto cond = std::make_unique<ast::Expr>();
        cond->kind = ast::ExKind::Ident;
        cond->span = s->span;
        cond->text = "true";
        s->exprs.push_back(std::move(cond));
        // `loop name: { ... }` gives break/continue a targetable loop label.
        if (cur().kind == Tok::Ident && atPunct(":", 1)) {
            s->label = advance().text;
            advance();
        }
        s->body = parseBlock();
        endBlock();
        return s;
    }
    if (atIdent("once")) {
        advance();
        s->kind = ast::StKind::DoWhile;
        s->body = parseBlock();
        endBlock();
        auto cond = std::make_unique<ast::Expr>();
        cond->kind = ast::ExKind::Ident;
        cond->span = s->span;
        cond->text = "false";
        s->cond = std::move(cond);
        return s;
    }
    if (atIdent("repeat")) {
        advance();
        s->kind = ast::StKind::DoWhile;
        s->body = parseBlock();
        endBlock();
        if (!atIdent("while")) {
            diags_.report(s->span.line, s->span.col,
                          "expected 'while' after 'repeat { ... }'");
            throw Abort("repeat");
        }
        advance();
        s->cond = parseExpr();
        if (atPunct(";")) advance();
        return s;
    }
    if (atIdent("while")) {
        advance();
        s->kind = ast::StKind::While;
        s->exprs.push_back(parseExpr());
        s->body = parseBlock();
        endBlock();
        if (atIdent("else")) {
            advance();
            s->elseBody = parseBlock();
            endBlock();
        }
        return s;
    }

    if (atIdent("do")) {
        // do { body } while cond ;        -> DoWhile (runs body once, then
        // do { body } while pat = expr ;  -> tests cond; with a binding
        //    pattern, cond's value binds each round)
        advance();
        s->kind = ast::StKind::DoWhile;
        s->body = parseBlock();            // parseBlock consumes '{' itself
        endBlock();
        if (!atIdent("while")) {
            diags_.report(s->span.line, s->span.col,
                          "expected 'while' after 'do { ... }'");
            throw Abort("dowhile");
        }
        advance();                          // 'while'
        if (cur().kind == Tok::Ident && atOp("=", 1) &&
            !isKeyword(cur().text)) {
            // search-loop form:  while pat = expr
            auto p = parsePattern();
            advance();                      // '='
            s->pat = std::move(p);
        }
        s->cond = parseExpr();
        if (atPunct(";")) advance();        // optional trailing ';' (C-style)
        return s;
    }

    if (atIdent("gather")) {
        advance();
        // gather { seeds }  body   — worklist loop
        if (atPunct("{")) {
            advance();                                  // seed block '{'
            s->kind = ast::StKind::Gather;
            while (!atPunct("}")) {
                if (atPunct(",")) { advance(); continue; }
                s->seedExprs.push_back(parseExpr());
                if (atPunct(",")) advance();
            }
            advance();                                  // seed block '}'
            s->body = parseBlock();
            endBlock();
            return s;
        }
    }

    if (atIdent("for")) {
        advance();
        s->kind = ast::StKind::For;
        s->pat = parseForPattern();
        if (!atIdent("in")) {
            diags_.report(cur().line, cur().col, "expected 'in' in for loop");
            throw Abort("forin");
        }
        advance();
        s->exprs.push_back(parseExpr());
        s->body = parseBlock();
        endBlock();
        if (atIdent("else")) {
            advance();
            s->elseBody = parseBlock();
            endBlock();
        }
        return s;
    }

    if (atIdent("each")) {
        advance();
        s->kind = ast::StKind::For;
        s->pat = parseForPattern();
        if (!atIdent("in")) {
            diags_.report(cur().line, cur().col, "expected 'in' in each loop");
            throw Abort("eachin");
        }
        advance();
        s->exprs.push_back(parseExpr());
        s->body = parseBlock();
        endBlock();
        if (atIdent("else")) {
            advance();
            s->elseBody = parseBlock();
            endBlock();
        }
        return s;
    }

    if (atIdent("match") || atIdent("when")) {
        advance();
        s->kind = ast::StKind::Match;
        s->exprs.push_back(parseExpr());
        expectPunct("{");
        for (;;) {
            if (atPunct("}") || at(Tok::Eof)) break;    // '}' via endBlock below
            ast::MatchArm arm;
            if (atIdent("otherwise")) {
                advance();
                arm.pat = std::make_unique<ast::Pat>();
                arm.pat->kind = ast::PatKind::Wild;
                arm.pat->span = s->span;
            } else {
                expect(Tok::Ident, "'case'");               // consumes 'case'
                arm.pat = parsePattern();
            }
            if (atIdent("if") || atIdent("where")) {
                advance();
                arm.guard = parseExpr();
            }
            arm.body = parseBlock();
            endBlock();
            s->arms.push_back(std::move(arm));
        }
        endBlock();
        return s;
    }

    if (atIdent("select")) {
        advance();
        s->kind = ast::StKind::Select;
        if (atIdent("biased")) { advance(); s->selBiased = true; }
        expectPunct("{");
        for (;;) {
            if (atPunct("}") || at(Tok::Eof)) break;
            // Optional non-blocking tail: `else { ... }` runs when no arm is
            // ready (POWER_PLAN §2.10).
            if (atIdent("else")) {
                advance();
                s->elseBody = parseBlock();
                endBlock();
                break;
            }
            expect(Tok::Ident, "'case'");               // consumes 'case'
            ast::Stmt::SelArm arm;
            if (cur().kind == Tok::Ident && atOp("=", 1)) {
                arm.bind = advance().text;
                advance();                              // '='
            }
            if (atOp("<-")) {
                advance();                              // receive-discard prefix
                arm.chanOp = parseExpr();
            } else {
                arm.chanOp = parseExpr();
            }
            if (atIdent("if")) {
                advance();
                arm.guard = parseExpr();
            }
            arm.body = parseBlock();
            endBlock();
            s->selArms.push_back(std::move(arm));
        }
        endBlock();
        return s;
    }

    if (atIdent("unsafe")) {
        advance();
        s->kind = ast::StKind::Unsafe;
        s->body = parseBlock();
        endBlock();
        return s;
    }

    if (atIdent("try") && atPunct("{", 1)) {
        advance();                                        // 'try'
        s->kind = ast::StKind::Try;
        s->body = parseBlock();
        endBlock();
        if (atIdent("catch")) {
            advance();                                    // 'catch'
            if (cur().kind == Tok::Ident && !isKeyword(cur().text) &&
                atPunct("{", 1)) {
                s->catchParam = advance().text;
            }
            s->elseBody = parseBlock();
            endBlock();
        } else {
            s->elseBody.clear();   // a `try` with no `catch` re-throws (no-op)
        }
        return s;
    }

    diags_.report(s->span.line, s->span.col, "internal: unknown compound statement");
    throw Abort("compound");
}

// ---------------------------------------------------------------------------
// simple statements
// ---------------------------------------------------------------------------

ast::StmtP Parser::parseSimple() {
    auto s = parseSimpleStmt();
    expectPunct(";");                                   // statements end with ';'
    return s;
}

ast::StmtP Parser::parseSimpleStmt() {
    auto s = std::make_unique<ast::Stmt>();
    s->span = spanHere();

    if (cur().kind == Tok::Ident) {
        const std::string& w = cur().text;
        if (w == "pass")    { advance(); s->kind = ast::StKind::Pass; return s; }
        if (w == "del") {
            advance();
            s->kind = ast::StKind::Del;
            s->exprs.push_back(parseExpr());
            return s;
        }
        if (w == "local" && cur(1).kind == Tok::Ident && !isKeyword(cur(1).text)) {
            advance();
            s->kind = ast::StKind::LocalDecl;
            s->target = parseExpr();
            if (atPunct(":")) { advance(); s->declType = parseType(); }
            if (atOp("=")) { advance(); s->value = parseExpr(); }
            return s;
        }
        if (w == "global" && cur(1).kind == Tok::Ident && !isKeyword(cur(1).text)) {
            advance();
            s->kind = ast::StKind::GlobalDecl;
            s->target = parseExpr();
            if (atPunct(":")) { advance(); s->declType = parseType(); }
            if (atOp("=")) { advance(); s->value = parseExpr(); }
            return s;
        }
        if (w == "temp" && cur(1).kind == Tok::Ident && !isKeyword(cur(1).text)) {
            advance();
            s->kind = ast::StKind::TempDecl;
            s->tempVarName = advance().text;            // name
            if (cur().kind != Tok::Int)
                diags_.report(cur().line, cur().col,
                              "expected usage limit after 'temp <name>'");
            else
                s->tempBudget = std::stoi(advance().text);
            if (atPunct(":")) { advance(); s->declType = parseType(); }
            if (atOp("=")) { advance(); s->value = parseExpr(); }
            else diags_.report(cur().line, cur().col, "expected '=' in 'temp' declaration");
            return s;
        }
        if (w == "bucket") {
            advance();
            s->kind = ast::StKind::BucketDecl;
            if (atIdent("release")) {
                advance();
                s->bucketRelease = true;
            }
            if (cur().kind == Tok::Ident && !isKeyword(cur().text))
                s->tempVarName = advance().text;
            else
                diags_.report(cur().line, cur().col,
                              "expected variable name after 'bucket'");
            if (atOp("=")) { advance(); s->value = parseExpr(); }
            return s;
        }
        if (w == "yield") {
            advance();
            s->kind = ast::StKind::Yield;
            if (!atPunct(";")) s->exprs.push_back(parseExpr());
            return s;
        }
        if (w == "goto") {
            advance();
            s->kind = ast::StKind::Goto;
            if (cur().kind != Tok::Ident)
                diags_.report(cur().line, cur().col,
                              "expected label name after 'goto'");
            else
                s->label = advance().text;
            return s;
        }
        if (w == "return") {
            advance();
            s->kind = ast::StKind::Return;
            if (!atPunct(";") && !at(Tok::Eof)) {
                s->exprs.push_back(parseExpr());
                while (atPunct(",")) { advance(); s->exprs.push_back(parseExpr()); }
            }
            return s;
        }
        if (w == "raise") {
            advance();
            s->kind = ast::StKind::Raise;
            s->exprs.push_back(parseExpr());
            return s;
        }
        if (w == "break") {
            advance();
            s->kind = ast::StKind::Break;
            if (cur().kind == Tok::Ident) s->label = advance().text;
            return s;
        }
        if (w == "continue") {
            advance();
            s->kind = ast::StKind::Continue;
            if (cur().kind == Tok::Ident) s->label = advance().text;
            return s;
        }
        if (w == "defer") {
            advance();
            s->kind = ast::StKind::Defer;
            s->exprs.push_back(parseExpr());
            return s;
        }
        if (w == "spawn") {
            advance();
            s->kind = ast::StKind::Spawn;
            s->exprs.push_back(parseExpr());
            return s;
        }
        if (w == "using" && cur(1).kind == Tok::Ident && !isKeyword(cur(1).text)) {
            // `using name = expr;` — a block-scoped binding whose value is
            // released (via its `drop` method) when the enclosing block exits.
            advance();
            s->kind = ast::StKind::Using;
            s->target = parseExpr();
            if (atPunct(":")) { advance(); s->declType = parseType(); }
            if (atOp("=")) { advance(); s->value = parseExpr(); }
            else diags_.report(cur().line, cur().col,
                               "expected '=' in 'using' declaration");
            return s;
        }
        if (w == "var" || w == "mut" || w == "immut" || w == "signed" ||
            w == "unsigned") {
            // Rust-style binding modifiers, combinable in any order:
            //   mut / var     -> mutable binding (var is the legacy alias)
            //   immut         -> explicitly read-only (the default)
            //   signed        -> Int  (i64, negative and positive)
            //   unsigned      -> UInt (u64, non-negative)
            bool sawMut = false, sawImmut = false, conflicting = false;
            std::string signKw;                 // "Int" | "UInt" | ""
            while (cur().kind == Tok::Ident &&
                   (cur().text == "var" || cur().text == "mut" ||
                    cur().text == "immut" || cur().text == "signed" ||
                    cur().text == "unsigned")) {
                const std::string m = advance().text;
                if (m == "mut" || m == "var") {
                    if (sawImmut) conflicting = true;
                    sawMut = true;
                } else if (m == "immut") {
                    if (sawMut) conflicting = true;
                    sawImmut = true;
                } else if (m == "signed") {
                    if (!signKw.empty() && signKw != "Int") conflicting = true;
                    signKw = "Int";
                } else {                        // unsigned
                    if (!signKw.empty() && signKw != "UInt") conflicting = true;
                    signKw = "UInt";
                }
            }
            if (conflicting)
                diags_.report(s->span.line, s->span.col,
                              "conflicting binding modifiers");
            if (cur().kind == Tok::Ident && !isKeyword(cur().text)) {
                s->kind = ast::StKind::VarDecl;
                s->varKw = sawMut;
                s->immutKw = sawImmut && !sawMut;
                auto name = std::make_unique<ast::Expr>();
                name->kind = ast::ExKind::Ident;
                name->span = spanHere();
                name->text = advance().text;
                s->target = std::move(name);
                if (atPunct(":")) {
                    advance();
                    s->declType = parseType();
                    if (!signKw.empty())
                        diags_.report(s->span.line, s->span.col,
                                      "'" +
                                          std::string(signKw == "Int"
                                                          ? "signed"
                                                          : "unsigned") +
                                          "' modifier cannot be combined with "
                                          "an explicit type annotation");
                } else if (!signKw.empty()) {
                    s->declType = ast::Type::makeName(signKw, s->span);
                }
                if (atOp("=")) { advance(); s->value = parseExpr(); }
                return s;
            }
            diags_.report(s->span.line, s->span.col,
                          "expected an identifier after binding modifier");
            throw Abort("binding-modifier");
        }
    }

    ast::ExprP first = parseExpr();

    // PEP 572: an unparenthesized walrus at the start of a statement is an
    // error. Write `(x := ...)` or the assignment statement `x = ...` instead;
    // inside a condition or a larger expression it is fine.
    if (first && first->kind == ast::ExKind::AssignExpr && !first->paren) {
        diags_.report(first->span.line, first->span.col,
                      "E-WALRUS-STMT: assignment expression ':=' cannot stand "
                      "alone at the start of a statement; parenthesize it");
        throw Abort("walrus-stmt");
    }

    // Annotated immutable binding:  name : Type = value
    if (first && first->kind == ast::ExKind::Ident && atPunct(":")) {
        s->kind = ast::StKind::VarDecl;
        s->target = std::move(first);
        advance();
        s->declType = parseType();
        expectOp("=");
        s->value = parseExpr();
        return s;
    }

    std::vector<ast::ExprP> targets;
    targets.push_back(std::move(first));
    while (atPunct(",")) {
        advance();
        targets.push_back(parseExpr());
    }

    if (atOp("=")) {
        s->kind = ast::StKind::Assign;
        s->assignTargets = targets.size();   // not recoverable from exprs alone
        for (auto& tgt : targets) s->exprs.push_back(std::move(tgt));
        advance();
        s->exprs.push_back(parseExpr());                // values
        while (atPunct(",")) { advance(); s->exprs.push_back(parseExpr()); }
        return s;
    }
    if (targets.size() == 1) {
        if (cur().kind == Tok::Op && isAugOp(cur().text)) {
            s->kind = ast::StKind::AugAssign;
            s->augOp = advance().text;
            s->exprs.push_back(std::move(targets[0]));
            s->exprs.push_back(parseExpr());
            return s;
        }
        s->kind = ast::StKind::ExprStmt;
        s->exprs.push_back(std::move(targets[0]));
        return s;
    }
    diags_.report(cur().line, cur().col,
                  "expected '=' after comma-separated targets");
    throw Abort("assignlist");
}

// ---------------------------------------------------------------------------
// patterns
// ---------------------------------------------------------------------------

static ast::PatP mkPat(ast::PatKind k, ast::Span s);

ast::PatP Parser::parsePattern() {
    // or-pattern: p1 | p2 | ...   (lowest precedence in patterns)
    auto first = parseCtorOrBind();
    if (!atOp("|")) return first;
    auto orp = mkPat(ast::PatKind::Or, first->span);
    orp->alts.push_back(std::move(first));
    while (atOp("|")) {
        advance();
        orp->alts.push_back(parseCtorOrBind());
    }
    return orp;
}

ast::PatP Parser::parseForPattern() {
    // `parsePattern` also accepts the Rust-style `name in subpattern` alias.
    // In a loop/comprehension the first `in` is the iteration delimiter.
    if (cur().kind == Tok::Ident && cur(1).kind == Tok::Ident &&
        cur(1).text == "in") {
        auto pat = std::make_unique<ast::Pat>();
        pat->kind = ast::PatKind::Bind;
        pat->span = ast::Span{cur().line, cur().col,
                              cur().endLine, cur().endCol};
        pat->bindName = advance().text;
        return pat;
    }
    return parsePattern();
}

static ast::PatP mkPat(ast::PatKind k, ast::Span s) {
    auto p = std::make_unique<ast::Pat>();
    p->kind = k;
    p->span = s;
    return p;
}

static ast::ExprP litFromToken(const Token& t) {
    auto e = std::make_unique<ast::Expr>();
    e->span = ast::Span{t.line, t.col, t.endLine, t.endCol};
    switch (t.kind) {
        case Tok::Int:   e->kind = ast::ExKind::Int;   e->text = t.text; break;
        case Tok::Float: e->kind = ast::ExKind::Float; e->text = t.text; break;
        case Tok::Char:  e->kind = ast::ExKind::CharLit; e->text = t.text; break;
        case Tok::StrNormal: case Tok::StrRaw:
        case Tok::StrByte:   case Tok::StrC:
            e->kind = ast::ExKind::Str; e->text = t.text;
            e->flavor = t.kind == Tok::StrRaw   ? ast::StrFlavor::Raw
                      : t.kind == Tok::StrByte   ? ast::StrFlavor::Byte
                      : t.kind == Tok::StrC      ? ast::StrFlavor::C
                                                 : ast::StrFlavor::Normal;
            break;
        default:
            e->kind = ast::ExKind::Ident;               // true/false/none words
            e->text = t.text;
            break;
    }
    return e;
}

ast::PatP Parser::parseCtorOrBind() {
    ast::Span sp = spanHere();

    // wildcard
    if (cur().kind == Tok::Ident && cur().text == "_") {
        advance();
        return mkPat(ast::PatKind::Wild, sp);
    }

    // Never pattern: an uninhabited pattern that deliberately matches no value.
    if (atOp("!")) {
        advance();
        return mkPat(ast::PatKind::Never, sp);
    }

    // ref pattern: `&pat` dereferences the subject before matching `pat`.
    // Transparent in the v1 value model (subject is matched in place).
    if (atOp("&") || atOp("*")) {
        advance();
        auto r = mkPat(ast::PatKind::Ref, sp);
        r->inner = parsePattern();
        return r;
    }

    // slice / list pattern:  [p1, p2, ..rest]  |  [p1, p2]
    if (atPunct("[")) {
        advance();
        auto sl = mkPat(ast::PatKind::Slice, sp);
        while (!atPunct("]")) {
            if (atPunct(",")) { advance(); continue; }
// rest: `..` [name]
            if (atOp("..")) {
                if (sl->hasRest) {
                    diags_.report(cur().line, cur().col,
                                  "duplicate rest pattern");
                    throw Abort("pattern");
                }
                advance();
                sl->hasRest = true;                       // even unnamed `..`
                sl->restIndex = sl->elems.size();
                if (cur().kind == Tok::Ident && cur().text != "_")
                    sl->restName = advance().text;
                if (atPunct(",")) advance();
                continue;
            }
            sl->elems.push_back(parsePattern());
            if (atPunct(",")) advance();
            else break;
        }
        expectPunct("]");
        return sl;
    }

    // group / tuple pattern
    if (atPunct("(")) {
        advance();
        if (atPunct(")")) {                             // () unit
            advance();
            return mkPat(ast::PatKind::Tuple, sp);
        }
        // rest-only or leading rest: (..) | (..tail, ...)
        if (atOp("..")) {
            advance();
            auto tup = mkPat(ast::PatKind::Tuple, sp);
            tup->hasRest = true;
            tup->restIndex = 0;
            if (cur().kind == Tok::Ident && cur().text != "_")
                tup->restName = advance().text;
            if (!atPunct(")")) {
                while (atPunct(",")) {
                    advance();
                    if (atPunct(")")) break;
                    tup->elems.push_back(parsePattern());
                    if (atPunct(",")) advance();
                    else break;
                }
            }
            expectPunct(")");
            return tup;
        }
        auto first = parsePattern();
        if (atPunct(",")) {
            auto tup = mkPat(ast::PatKind::Tuple, sp);
            tup->elems.push_back(std::move(first));
            while (atPunct(",")) {
                advance();
                if (atPunct(")")) break;
                if (atOp("..")) {                       // rest in tuple
                    if (tup->hasRest) {
                        diags_.report(cur().line, cur().col,
                                      "duplicate rest pattern");
                        throw Abort("pattern");
                    }
                    advance();
                    tup->hasRest = true;
                    tup->restIndex = tup->elems.size();
                    if (cur().kind == Tok::Ident && cur().text != "_")
                        tup->restName = advance().text;
                    if (atPunct(",")) advance();
                    continue;
                }
                tup->elems.push_back(parsePattern());
            }
            expectPunct(")");
            return tup;
        }
        expectPunct(")");
        return first;                                   // grouping
    }

    // literal / range patterns
    bool minus = atOp("-");
    if (minus || cur().kind == Tok::Int || cur().kind == Tok::Float ||
        cur().kind == Tok::Char || cur().kind == Tok::StrNormal ||
        cur().kind == Tok::StrRaw || ((cur().kind == Tok::Ident) &&
            (cur().text == "true" || cur().text == "false" ||
             cur().text == "none" || cur().text == "nil"))) {
        auto lit = std::make_unique<ast::Expr>();
        if (minus) {
            advance();
            lit->kind = ast::ExKind::Unary;
            lit->op = "-";
            lit->rhs = litFromToken(expect(cur().kind == Tok::Int ? Tok::Int : Tok::Float,
                                           "number"));
        } else {
            lit = litFromToken(advance());
        }
        if (atOp("..") || atOp("..=")) {                // range pattern
            bool incl = cur().text == "..=";
            advance();
            auto r = mkPat(ast::PatKind::Range, sp);
            r->lo = mkPat(ast::PatKind::Literal, sp);
            r->lo->literal = std::move(lit);
            bool neg2 = atOp("-");
            if (neg2) advance();
            Tok hiKind = cur().kind;
            if (hiKind != Tok::Int && hiKind != Tok::Float &&
                hiKind != Tok::Char && hiKind != Tok::StrNormal &&
                hiKind != Tok::StrRaw)
                hiKind = Tok::Int;
            auto num = expect(hiKind, "range upper bound");
            auto hiLit = litFromToken(num);
            if (neg2) {
                auto u = std::make_unique<ast::Expr>();
                u->kind = ast::ExKind::Unary;
                u->op = "-";
                u->rhs = std::move(hiLit);
                hiLit = std::move(u);
            }
            r->hi = mkPat(ast::PatKind::Literal, sp);
            r->hi->literal = std::move(hiLit);
            r->inclusive = incl;
            return r;
        }
        auto p = mkPat(ast::PatKind::Literal, sp);
        p->literal = std::move(lit);
        return p;
    }

    // identifier-led: ctor or binding
    if (cur().kind != Tok::Ident) {
        diags_.report(cur().line, cur().col,
                      "expected pattern, found '" + cur().text + "'");
        throw Abort("pattern");
    }

    // struct-pattern form: `Point { x: 0, .. }`.  It shares the Ctor
    // representation with tuple/enum patterns; the runtime already performs
    // name-based field lookup and naturally ignores unspecified fields.
    // A match arm body also follows an identifier pattern (`case Point { ... }`).
    // Require a field marker or `..` before treating the brace as a struct
    // pattern, preserving the existing `case &Point { "body"; }` spelling.
    const bool structPatternBrace =
        atPunct("{", 1) &&
        (atOp("..", 2) ||
         (cur(2).kind == Tok::Ident && atPunct(":", 3)));
    if (structPatternBrace) {
        auto p = mkPat(ast::PatKind::Ctor, sp);
        p->ctorName = advance().text;
        advance();                                      // '{'
        while (!atPunct("}")) {
            if (atPunct(",")) { advance(); continue; }
            if (atOp("..")) {
                advance();
                p->hasRest = true;
                if (atPunct(",")) advance();
                continue;
            }
            ast::PatField fld;
            fld.name = expect(Tok::Ident, "struct pattern field name").text;
            expectPunct(":");
            fld.pat = parsePattern();
            p->fields.push_back(std::move(fld));
            if (atPunct(",")) advance();
            else break;
        }
        expectPunct("}");
        return p;
    }

    if (atPunct("(", 1)) {                              // ctor pattern
        auto p = mkPat(ast::PatKind::Ctor, sp);
        p->ctorName = advance().text;
        advance();                                      // (
        while (!atPunct(")")) {
            if (atPunct(",")) { advance(); continue; }
            ast::PatField fld;
            if (cur().kind == Tok::Ident && atPunct(":", 1)) {
                fld.name = advance().text;
                advance();                              // ':'
                fld.pat = parsePattern();
            } else {
                fld.pat = parsePattern();
            }
            p->fields.push_back(std::move(fld));
            if (atPunct(",")) advance();
            else break;
        }
        expectPunct(")");
        return p;
    }

    // binding [var] name [is type]  |  sub-pat @ name (Rust-style alias)
    auto p = mkPat(ast::PatKind::Bind, sp);
    if ((atIdent("var") || atIdent("mut") || atIdent("immut")) &&
        cur(1).kind == Tok::Ident) advance();
    p->bindName = expect(Tok::Ident, "binding name").text;
    if (atIdent("is")) { advance(); p->bindType = parseType(); }
    if (atIdent("in")) {
        advance();
        auto alias = mkPat(ast::PatKind::BindAlias, sp);
        alias->bindName = p->bindName;
        alias->bindType = std::move(p->bindType);
        alias->aliasSub = parseCtorOrBind();
        return alias;
    }
    if (atOp("@")) {                                   // name @ sub-pattern
        advance();
        auto alias = mkPat(ast::PatKind::BindAlias, sp);
        alias->bindName = p->bindName;
        alias->bindType = std::move(p->bindType);
        alias->aliasSub = parsePattern();
        return alias;
    }
    return p;
}

// ---------------------------------------------------------------------------
// types
// ---------------------------------------------------------------------------

ast::TypeP Parser::parseBaseType() {
    ast::Span sp = spanHere();
    // M3: `typeof(expr)` in type position — the type is the checker's inferred
    // type of the expression (no runtime side effects).
    if (atIdent("typeof") && atPunct("(", 1)) {
        advance();
        expectPunct("(");
        ast::ExprP expr = parseExpr();
        expectPunct(")");
        return ast::Type::makeTypeOf(std::move(expr), sp);
    }
    if (atIdent("fn")) {
        advance();
        std::vector<ast::TypeP> ps;
        expectPunct("(");
        while (!atPunct(")")) {
            if (atPunct(",")) { advance(); continue; }
            ps.push_back(parseType());
            if (atPunct(",")) advance();
            else break;
        }
        expectPunct(")");
        ast::TypeP ret;
        if (atOp("->")) { advance(); ret = parseType(); }
        return ast::Type::makeFn(std::move(ps), std::move(ret), sp);
    }
    if (cur().kind == Tok::Ident) {
        auto nameTok = advance();
        std::string typeName = nameTok.text;
        // Qualified type aliases (for example `error.result[T]`) are kept as
        // one type name. This is deliberately limited to identifier segments;
        // expressions and module imports retain their existing parsing paths.
        while (atPunct(".") && cur(1).kind == Tok::Ident) {
            advance();
            typeName += "." + advance().text;
        }
        std::vector<ast::TypeP> gens;
        if (atPunct("[")) {
            advance();
            while (!atPunct("]")) {
                if (atPunct(",")) { advance(); continue; }
                gens.push_back(parseType());
                if (atPunct(",")) advance();
                else break;
            }
            expectPunct("]");
        }
        return ast::Type::makeName(typeName, spanOf(nameTok),
                                   std::move(gens));
    }
    if (atPunct("(")) {
        advance();
        if (atPunct(")")) { advance(); return ast::Type::makeName("none", sp); }
        std::vector<ast::TypeP> ts;
        ts.push_back(parseType());
        bool tuple = false;
        while (atPunct(",")) {
            advance();
            tuple = true;
            if (atPunct(")")) break;
            ts.push_back(parseType());
        }
        expectPunct(")");
        if (!tuple) return std::move(ts[0]);            // grouping
        return ast::Type::makeTuple(std::move(ts), sp);
    }
    diags_.report(sp.line, sp.col, "expected type, found '" + cur().text + "'");
    throw Abort("type");
}

ast::TypeP Parser::parseType() {
    ast::Span sp = spanHere();
    ast::TypeP t;
    if (atOp("*")) {
        advance();
        t = ast::Type::makePointer(parseType(), sp);
    } else if (atOp("&")) {
        advance();
        bool mut = atIdent("mut") && cur(1).kind == Tok::Ident;
        if (mut) advance();
        t = ast::Type::makeRef(parseType(), mut, sp);
    } else {
        t = parseBaseType();
    }
    while (atOp("?")) {
        advance();
        t = ast::Type::makeOptional(std::move(t), spanHere());
    }
    if (atOp("|")) {
        std::vector<ast::TypeP> members;
        members.push_back(std::move(t));
        while (atOp("|")) {
            advance();
            members.push_back(parseType());
        }
        t = ast::Type::makeUnion(std::move(members), sp);
    }
    return t;
}

// ---------------------------------------------------------------------------
// expressions — precedence ladder (grammar §2)
// ---------------------------------------------------------------------------

bool Parser::tryParseLambda(ast::ExprP& out) {
    if (!atPunct("(")) return false;
    size_t j = idx_;
    int depth = 0;
    bool okShape = true;
    for (;; ++j) {
        if (j >= toks_.size()) return false;
        const Token& t = toks_[j];
        if (t.kind == Tok::Eof || t.kind == Tok::Newline) return false;
        if (t.kind == Tok::Punct) {
            if (t.text == "(") { ++depth; continue; }
            if (t.text == ")") {
                if (--depth == 0) { ++j; break; }
                continue;
            }
            if (depth == 1 && t.text != ",") okShape = false;
            continue;
        }
        if (depth >= 1 && t.kind != Tok::Ident) okShape = false;
    }
    if (!okShape) return false;
    if (j >= toks_.size() || toks_[j].kind != Tok::Op || toks_[j].text != "=>")
        return false;

    advance();                                          // (
    auto lam = std::make_unique<ast::Expr>();
    lam->kind = ast::ExKind::Lambda;
    lam->span = spanHere();
    while (!atPunct(")")) {
        lam->lambdaParams.push_back(expect(Tok::Ident, "lambda parameter").text);
        if (atPunct(",")) advance();
        else break;
    }
    expectPunct(")");    expectOp("=>");
    lam->rhs = parseExpr();
    out = std::move(lam);
    return true;
}

// `fn (params) [-> ret] { body }` — a block-bodied closure. Distinct from a
// function declaration (`fn name(...)`) by the `(` immediately after `fn`.
ast::ExprP Parser::parseFnClosure() {
    auto lam = std::make_unique<ast::Expr>();
    lam->kind = ast::ExKind::Lambda;
    lam->span = spanHere();
    advance();                                      // 'fn'
    lam->closureParams = parseParamList();
    if (atOp("->")) {
        advance();
        lam->retType = parseType();
    }
    if (!atPunct("{")) {
        diags_.report(cur().line, cur().col,
                      "expected '{' to start the fn closure body");
        throw Abort("fnclosure");
    }
    lam->lambdaBody = parseBlock();
    lam->isBlockClosure = true;
    endBlock();
    return lam;
}

ast::ExprP Parser::parseExpr() {
    ast::Span sp = spanHere();
    if (atIdent("spawn")) {                             // spawn as expression
        auto e = std::make_unique<ast::Expr>();
        e->kind = ast::ExKind::Unary;
        e->op = "spawn";
        e->span = sp;
        advance();
        e->rhs = parseExpr();
        return e;
    }
    if (atIdent("for")) {                               // generator expression
        auto g = std::make_unique<ast::Expr>();
        g->kind = ast::ExKind::Generator;
        g->span = sp;
        g->clauses.emplace_back();
        g->clauses.back().isFor = true;
        advance();
        g->clauses.back().pat = parseForPattern();
        if (!atIdent("in")) {
            diags_.report(cur().line, cur().col, "expected 'in' in generator");
            throw Abort("genin");
        }
        advance();
        g->clauses.back().iter = parseExpr();
        for (;;) {
            if (atIdent("for")) {
                g->clauses.emplace_back();
                g->clauses.back().isFor = true;
                advance();
                g->clauses.back().pat = parseForPattern();
                if (!atIdent("in")) {
                    diags_.report(cur().line, cur().col, "expected 'in'");
                    throw Abort("genin");
                }
                advance();
                g->clauses.back().iter = parseExpr();
            } else if (atIdent("if")) {
                g->clauses.emplace_back();
                g->clauses.back().isFor = false;
                advance();
                g->clauses.back().cond = parseExpr();
            } else {
                break;
            }
        }
        if (!atIdent("yield")) {
            diags_.report(cur().line, cur().col, "expected 'yield' in generator");
            throw Abort("genyield");
        }
        advance();
        g->elems.push_back(parseExpr());                // yielded value
        return g;
    }
    if (atIdent("if")) return parseCondExpr();

    if (atIdent("async") && atIdent("fn", 1) && atPunct("(", 2)) {
        advance();                                       // 'async'
        auto lam = parseFnClosure();
        lam->isAsync = true;
        return lam;
    }
    if (atIdent("fn") && atPunct("(", 1)) return parseFnClosure();

    ast::ExprP lam;
    if (tryParseLambda(lam)) return lam;
    return parseTernary();
}

ast::ExprP Parser::parseTernary() {
    // C-style `cond ? then : else`, right-associative, lower precedence than
    // every binary operator and the pipe. It shares ExKind::Cond with the
    // `if c { a } else { b }` expression, so the checker/VM/tree-walker need no
    // new node. The `?` propagation operator keeps precedence because
    // parsePostfix declines to consume a `?` that opens a ternary (see
    // ternaryQuestion()).
    ast::ExprP cond = parsePipe();
    if (!atOp("?") || !ternaryQuestion()) return cond;
    ast::Span sp = spanHere();
    advance();                                          // '?'
    ast::ExprP thenE = parsePipe();
    if (!atPunct(":")) {
        diags_.report(cur().line, cur().col,
                      "expected ':' in ternary expression 'cond ? a : b'");
        throw Abort("ternary");
    }
    advance();                                          // ':'
    ast::ExprP elseE = parseTernary();                  // right-assoc
    auto e = std::make_unique<ast::Expr>();
    e->kind = ast::ExKind::Cond;
    e->span = sp;
    e->cond = std::move(cond);
    e->lhs = std::move(thenE);
    e->rhs = std::move(elseE);
    return e;
}

bool Parser::ternaryQuestion() const {
    // cur() is the '?'. Walk forward tracking bracket depth; a ':' at depth 0
    // before the expression terminates means this '?' opens a ternary. Nested
    // dicts/lambdas/slices keep their ':' behind a bracket, so they never count.
    int depth = 0;
    for (size_t i = 1;; ++i) {
        const Token& t = cur(i);
        if (t.kind == Tok::Eof || t.kind == Tok::Newline) return false;
        if (t.kind == Tok::Punct) {
            if (t.text == "(" || t.text == "[" || t.text == "{") { ++depth; continue; }
            if (t.text == ")" || t.text == "]" || t.text == "}") {
                if (depth == 0) return false;           // closes an outer group
                --depth;
                continue;
            }
            if (depth == 0 && t.text == ";") return false;
            if (depth == 0 && t.text == ",") return false;
            if (depth == 0 && t.text == ":") return true;
        }
    }
}

ast::ExprP Parser::makeIncrDecr(ast::ExprP target, const std::string& op,
                                bool postfix, ast::Span opSpan) {
    ast::Span sp = target ? target->span : spanHere();
    if (!target || target->kind != ast::ExKind::Ident) {
        diags_.report(sp.line, sp.col,
                      "'" + op + "' target must be a variable name");
        throw Abort("incdec");
    }
    std::string name = target->text;
    std::string sug = name + (op == "++" ? " += 1" : " -= 1");
    // M12 nudge, kept live: ++/-- are accepted as sugar, but we still point at
    // the explicit form the Kirn surface documents (`x += 1` / `x -= 1`).
    // The caret highlights the operator; the fix-it rewrites the whole
    // `x++` / `++x` span, which differs between the two spellings.
    uint32_t nameEnd = sp.endCol ? sp.endCol : sp.col + (uint32_t)name.size();
    SpanRange opRange{opSpan.line, opSpan.col, opSpan.line, opSpan.col + 2};
    SpanRange whole{sp.line, postfix ? sp.col : opSpan.col,
                    sp.line, postfix ? opSpan.col + 2 : nameEnd};
    diags_.warning(opRange)
        .code("W-nosugar")
        .msg("`" + name + op + "` is sugar for `" + sug + "`")
        .note(SpanRange::point(opSpan.line, opSpan.col),
              "prefer the explicit form `" + sug + "`; increment/decrement are "
              "not part of the canonical Kirn surface")
        .fixit(whole, sug)
        .emit();
    // lhs: a fresh binding node with the same name (the target tree is moved
    // into the arithmetic rhs, so it cannot be shared).
    auto lhs = std::make_unique<ast::Expr>();
    lhs->kind = ast::ExKind::Ident;
    lhs->text = name;
    lhs->span = sp;
    // rhs: name +/- 1
    auto one = std::make_unique<ast::Expr>();
    one->kind = ast::ExKind::Int;
    one->text = "1";
    one->span = sp;
    auto sum = std::make_unique<ast::Expr>();
    sum->kind = ast::ExKind::Binary;
    sum->op = (op == "++") ? "+" : "-";
    sum->span = sp;
    sum->lhs = std::move(target);
    sum->rhs = std::move(one);
    auto a = std::make_unique<ast::Expr>();
    a->kind = ast::ExKind::AssignExpr;
    a->span = sp;
    a->lhs = std::move(lhs);
    a->rhs = std::move(sum);
    // Mark as implicitly parenthesized so the statement-level walrus guard
    // (E-WALRUS-STMT) does not reject the desugared form.
    a->paren = true;
    (void)postfix;   // both spellings yield the updated value (documented)
    return a;
}

ast::ExprP Parser::parseCondExpr() {
    // Rust-style conditional expression:  if c { a } else { b }
    auto e = std::make_unique<ast::Expr>();
    e->kind = ast::ExKind::Cond;
    e->span = spanHere();
    advance();                                          // if
    e->cond = parseExpr();                              // condition
    expectPunct("{");
    e->lhs = parseExpr();                               // then-value
    expectPunct("}");
    if (!atIdent("else")) {
        diags_.report(cur().line, cur().col,
                      "expected 'else { ... }' in conditional expression");
        throw Abort("condelse");
    }
    advance();
    expectPunct("{");
    e->rhs = parseExpr();                               // else-value
    expectPunct("}");
    return e;
}

ast::ExprP Parser::parseCompExpr(ast::ExprP first) {
    auto e = std::make_unique<ast::Expr>();
    e->kind = ast::ExKind::ListComp;
    e->span = first->span;
    e->elems.push_back(std::move(first));               // element expr
    for (;;) {
        if (atIdent("for")) {
            e->clauses.emplace_back();
            e->clauses.back().isFor = true;
            advance();
            e->clauses.back().pat = parseForPattern();
            if (!atIdent("in")) {
                diags_.report(cur().line, cur().col, "expected 'in' in comprehension");
                throw Abort("compin");
            }
            advance();
            e->clauses.back().iter = parseExpr();
        } else if (atIdent("if")) {
            e->clauses.emplace_back();
            e->clauses.back().isFor = false;
            advance();
            e->clauses.back().cond = parseExpr();
        } else {
            break;
        }
    }
    return e;
}

static ast::ExprP bin(const char* op, ast::ExprP l, ast::ExprP r, ast::Span s) {
    auto e = std::make_unique<ast::Expr>();
    e->kind = ast::ExKind::Binary;
    e->op = op;
    e->lhs = std::move(l);
    e->rhs = std::move(r);
    e->span = s;
    return e;
}

ast::ExprP Parser::parsePipe() {
    // Pipe `a |> body` (M1). Lowest-precedence binary operator: the body is a
    // full walrus expression, so `x |> f(%) + 1` parses as `x |> (f(%) + 1)`.
    // Left-associative: `a |> f(%) |> g(%)` == `(a |> f(%)) |> g(%)`.
    ast::ExprP l = parseWalrus();
    while (atOp("|>")) {
        ast::Span sp = spanHere();
        advance();
        topicUse_.push_back(0);
        ast::ExprP body = parseWalrus();
        unsigned used = topicUse_.back();
        topicUse_.pop_back();
        if (used == 0) {
            // Unary sugar: `x |> f` == `x |> f(%)`. Wrap the whole body in a
            // call taking the implicit topic as its sole argument.
            auto call = std::make_unique<ast::Expr>();
            call->kind = ast::ExKind::Call;
            call->span = sp;
            call->lhs = std::move(body);
            auto topic = std::make_unique<ast::Expr>();
            topic->kind = ast::ExKind::Topic;
            topic->span = sp;
            ast::CallArg a;
            a.value = std::move(topic);
            call->args.push_back(std::move(a));
            body = std::move(call);
        }
        auto e = std::make_unique<ast::Expr>();
        e->kind = ast::ExKind::Pipe;
        e->span = sp;
        e->lhs = std::move(l);
        e->rhs = std::move(body);
        l = std::move(e);
    }
    return l;
}

ast::ExprP Parser::parseWalrus() {
    // `NAME := expr`. LHS is always a bare name; RHS is an elvis/or-level
    // expression, so `x := a ?? b` works while `x := y := z` needs parens
    // (matching PEP 572's "no unparenthesized chain").
    if (cur().kind == Tok::Ident && atOp(":=", 1)) {
        ast::Span sp = spanHere();
        std::string name = advance().text;
        advance();                                  // :=
        auto e = std::make_unique<ast::Expr>();
        e->kind = ast::ExKind::AssignExpr;
        e->span = sp;
        auto tgt = std::make_unique<ast::Expr>();
        tgt->kind = ast::ExKind::Ident;
        tgt->text = name;
        tgt->span = sp;
        e->lhs = std::move(tgt);
        e->rhs = parseElvis();
        return e;
    }
    return parseElvis();
}

// An `or`/`and` node that is an immediate (unparenthesized) operand: mixing it
// with `??` without parens is E-COALESCE-MIX (JS ES2020 no-mixing rule).
static bool isBareLogical(const ast::ExprP& e) {
    return e && e->kind == ast::ExKind::Binary &&
           (e->op == "or" || e->op == "and") && !e->paren;
}

ast::ExprP Parser::parseElvis() {
    ast::ExprP l = parseOr();
    while (atOp("??")) {
        ast::Span sp = spanHere();
        advance();
        ast::ExprP r = parseElvis();                // right-assoc chain
        if (isBareLogical(l) || isBareLogical(r)) {
            diags_.report(sp.line, sp.col,
                          "E-COALESCE-MIX: '?" "' cannot mix with 'and'/'or' "
                          "without parentheses");
            throw Abort("coalesce-mix");
        }
        auto e = std::make_unique<ast::Expr>();
        e->kind = ast::ExKind::Coalesce;
        e->span = sp;
        e->lhs = std::move(l);
        e->rhs = std::move(r);
        l = std::move(e);
    }
    return l;
}

ast::ExprP Parser::parseOr() {
    ast::ExprP l = parseAnd();
    while (atIdent("or")) {
        ast::Span sp = spanHere();
        advance();
        l = bin("or", std::move(l), parseAnd(), sp);
    }
    return l;
}
ast::ExprP Parser::parseAnd() {
    ast::ExprP l = parseNot();
    while (atIdent("and")) {
        ast::Span sp = spanHere();
        advance();
        l = bin("and", std::move(l), parseNot(), sp);
    }
    return l;
}
ast::ExprP Parser::parseNot() {
    if (atIdent("not")) {
        ast::Span sp = spanHere();
        advance();
        auto e = std::make_unique<ast::Expr>();
        e->kind = ast::ExKind::Unary;
        e->op = "not";
        e->span = sp;
        e->rhs = parseNot();
        return e;
    }
    return parseComparison();
}
ast::ExprP Parser::parseComparison() {
    ast::ExprP l = parseRange();
    while ((cur().kind == Tok::Op && isCmpTok(cur().text)) ||
           atIdent("is") || atIdent("in") ||
           (cur().kind == Tok::Ident && infixNames_.count(cur().text))) {
        ast::Span sp = spanHere();
        std::string op = advance().text;
        l = bin(op.c_str(), std::move(l), parseRange(), sp);
    }
    return l;
}
ast::ExprP Parser::parseRange() {
    ast::ExprP l = parseBitOr();
    if (atOp("..") || atOp("..=")) {
        std::string op = cur().text;
        ast::Span sp = spanHere();
        const Token& n = cur(1);
        bool closed =
            n.kind == Tok::Eof || n.kind == Tok::Newline || n.kind == Tok::Dedent ||
            (n.kind == Tok::Punct &&
             (n.text == "]" || n.text == ")" || n.text == "}" ||
              n.text == "," || n.text == ":"));
        advance();
        // Open-ended range (e.g. xs[8..]): closer follows; rhs stays null.
        ast::ExprP r = closed ? nullptr : parseBitOr();
        auto out = bin(op.c_str(), std::move(l), std::move(r), sp);
        if (out->rhs && atIdent("step")) {
            advance();
            out->rangeStep = parseBitOr();
        }
        return out;
    }
    return l;
}
ast::ExprP Parser::parseBitOr() {
    ast::ExprP l = parseBitXor();
    while (atOp("|")) {
        ast::Span sp = spanHere();
        advance();
        l = bin("|", std::move(l), parseBitXor(), sp);
    }
    return l;
}
ast::ExprP Parser::parseBitXor() {
    ast::ExprP l = parseBitAnd();
    while (atOp("^")) {
        ast::Span sp = spanHere();
        advance();
        l = bin("^", std::move(l), parseBitAnd(), sp);
    }
    return l;
}
ast::ExprP Parser::parseBitAnd() {
    ast::ExprP l = parseShift();
    while (atOp("&")) {
        ast::Span sp = spanHere();
        advance();
        l = bin("&", std::move(l), parseShift(), sp);
    }
    return l;
}
ast::ExprP Parser::parseShift() {
    ast::ExprP l = parseArith();
    while (atOp("<<") || atOp(">>")) {
        std::string op = cur().text;
        ast::Span sp = spanHere();
        advance();
        l = bin(op.c_str(), std::move(l), parseArith(), sp);
    }
    return l;
}
ast::ExprP Parser::parseArith() {
    ast::ExprP l = parseTerm();
    while (atOp("+") || atOp("-")) {
        nudgeIncDec();
        std::string op = cur().text;
        ast::Span sp = spanHere();
        advance();
        l = bin(op.c_str(), std::move(l), parseTerm(), sp);
    }
    return l;
}

// `++`/`--` are deliberately not Kirn syntax (grammar §9; EXP_PLAN A4.9; PLAN
// §5.4). This never adds syntax: the parse still fails, but a user who typed
// `x++`/`x--` gets a named diagnostic with the sanctioned `+= 1`/`-= 1` form
// instead of a bare "expected expression". Gated on the two operator tokens
// being adjacent and the next token terminating the expression, so genuine
// `a + +b` / `a - -b` / `a++b` (= `a + (+b)`) never trip it.
void Parser::nudgeIncDec() {
    const Token& a = cur();
    const Token& b = cur(1);
    if (b.kind != Tok::Op || b.text != a.text) return;
    if (a.line != b.line || b.col != a.col + 1) return;
    const Token& c = cur(2);
    bool term = c.kind == Tok::Eof || c.kind == Tok::Newline ||
                (c.kind == Tok::Punct &&
                 (c.text == ";" || c.text == ")" || c.text == "]" ||
                  c.text == "}" || c.text == ","));
    if (!term) return;
    std::string op2 = a.text + a.text;
    std::string fix = a.text + "= 1";
    diags_.warning(SpanRange{a.line, a.col, a.line, b.col + 1})
        .code("W-nosugar")
        .msg("`" + op2 + "` is not Kirn syntax")
        .note(SpanRange::point(a.line, a.col),
              "increment/decrement are written `" + fix + "`; there is no `" +
                  op2 + "` operator")
        .fixit(SpanRange{a.line, a.col, a.line, b.col + 1}, fix)
        .emit();
}
ast::ExprP Parser::parseTerm() {
    ast::ExprP l = parseUnary();
    while (atOp("*") || atOp("/") || atOp("%") || atOp("//") || atOp("@")) {
        std::string op = cur().text;
        ast::Span sp = spanHere();
        advance();
        l = bin(op.c_str(), std::move(l), parseUnary(), sp);
    }
    return l;
}
ast::ExprP Parser::parseUnary() {
    // `@comptime(expr)`: annotation-style force-compile-time expression.
    if (atOp("@") && atIdent("comptime", 1) && atPunct("(", 2)) {
        auto sp = spanHere();
        advance();                                      // '@'
        advance();                                      // 'comptime'
        expectPunct("(");
        auto e = std::make_unique<ast::Expr>();
        e->kind = ast::ExKind::Comptime;
        e->span = sp;
        e->lhs = parseExpr();
        expectPunct(")");
        return e;
    }
    if (atIdent("await")) {                             // await fut (POWER_PLAN §2)
        auto e = std::make_unique<ast::Expr>();
        e->kind = ast::ExKind::Unary;
        e->op = "await";
        e->span = spanHere();
        advance();
        e->rhs = parseUnary();
        return e;
    }
    if (atIdent("try") && atPunct("{", 1)) {           // try/catch expression
        auto e = std::make_unique<ast::Expr>();
        e->kind = ast::ExKind::Try;
        e->span = spanHere();
        e->blockTry = true;
        advance();
        e->blockBody = parseBlock();
        endBlock();
        if (!atIdent("catch")) {
            diags_.report(cur().line, cur().col,
                          "expected 'catch' after try expression");
            throw Abort("try-expr-catch");
        }
        advance();
        if (cur().kind == Tok::Ident && !isKeyword(cur().text) &&
            atPunct("{", 1))
            e->catchParam = advance().text;
        e->catchBody = parseBlock();
        endBlock();
        return e;
    }
    if (atIdent("try")) {                               // try expr (propagate)
        auto e = std::make_unique<ast::Expr>();
        e->kind = ast::ExKind::Unary;
        e->op = "try";
        e->span = spanHere();
        advance();
        e->rhs = parseUnary();
        return e;
    }
    if (atOp("++") || atOp("--")) {                     // prefix ++x / --x
        std::string op = cur().text;
        ast::Span osp = spanHere();
        advance();
        return makeIncrDecr(parseUnary(), op, /*postfix=*/false, osp);
    }
    if (atOp("&") && atIdent("mut", 1)) {
        auto e = std::make_unique<ast::Expr>();
        e->kind = ast::ExKind::Unary;
        e->span = spanHere();
        e->op = "&mut";
        advance();
        advance();
        e->rhs = parseUnary();
        return e;
    }
    if (atOp("-") || atOp("+") || atOp("~") || atOp("&") || atOp("*") ||
        atIdent("not")) {
        auto e = std::make_unique<ast::Expr>();
        e->kind = ast::ExKind::Unary;
        e->span = spanHere();
        e->op = advance().text;
        e->rhs = parseUnary();
        return e;
    }
    return parsePower();
}
ast::ExprP Parser::parsePower() {
    ast::ExprP l = parsePostfix();
    if (atOp("**")) {
        ast::Span sp = spanHere();
        advance();
        l = bin("**", std::move(l), parseUnary(), sp);      // right-assoc
    }
    while (atIdent("as")) {                             // checked cast
        advance();
        auto c = std::make_unique<ast::Expr>();
        c->kind = ast::ExKind::Cast;
        c->lhs = std::move(l);
        c->newType = parseType();
        if (c->lhs) c->span = c->lhs->span;
        l = std::move(c);
    }
    return l;
}

ast::CallArg Parser::parseCallArg() {
    ast::CallArg a;
    if (cur().kind == Tok::Ident && atPunct(":", 1) && !atIdent("if")) {
        a.name = advance().text;
        advance();                                      // ':'
    }
    a.value = parseExpr();
    return a;
}

ast::ExprP Parser::parseIndexBody(ast::ExprP obj) {
    expectPunct("[");
    auto idx = std::make_unique<ast::Expr>();
    idx->lhs = std::move(obj);
    idx->span = spanHere();

    if (atPunct(":")) {                                 // [:hi[:step]] / [:]
        advance();
        idx->kind = ast::ExKind::Slice;
        idx->op = ":";
        idx->elems.push_back(nullptr);
        idx->elems.push_back(atPunct(":") || atPunct("]") ? nullptr : parseExpr());
        if (atPunct(":")) {
            advance();
            idx->elems.push_back(atPunct("]") ? nullptr : parseExpr());
        }
        expectPunct("]");
        return idx;
    }

    ast::ExprP first = parseExpr();                     // may be a range expr
    if (atPunct(":")) {                                 // [lo:hi[:step]]
        advance();
        idx->kind = ast::ExKind::Slice;
        idx->op = ":";
        idx->elems.push_back(std::move(first));
        idx->elems.push_back(atPunct(":") || atPunct("]") ? nullptr : parseExpr());
        if (atPunct(":")) {
            advance();
            idx->elems.push_back(atPunct("]") ? nullptr : parseExpr());
        }
        expectPunct("]");
        return idx;
    }

    idx->kind = ast::ExKind::Index;                     // subscript (incl. ranges)
    idx->rhs = std::move(first);
    expectPunct("]");
    return idx;
}

ast::ExprP Parser::parsePostfix() {
    ast::ExprP e = parsePrimary();
    for (;;) {
        if (atPunct("(")) {                             // call
            advance();
            auto c = std::make_unique<ast::Expr>();
            c->kind = ast::ExKind::Call;
            c->span = spanHere();
            c->lhs = std::move(e);
            while (!atPunct(")")) {
                if (atPunct(",")) { advance(); continue; }
                c->args.push_back(parseCallArg());
                if (atPunct(",")) advance();
                else break;
            }
            expectPunct(")");
            e = std::move(c);
            continue;
        }
        if (atPunct("[")) {
            e = parseIndexBody(std::move(e));
            continue;
        }
        if (atPunct(".") || atOp(".?.") || atOp("?.")) {
            bool nilSafe = cur().kind == Tok::Op &&
                           (cur().text == ".?." || cur().text == "?.");
            advance();
            auto m = std::make_unique<ast::Expr>();
            m->kind = ast::ExKind::Member;
            m->span = spanHere();
            m->lhs = std::move(e);
            m->nilSafe = nilSafe;
            m->text = expect(Tok::Ident, "member name").text;
            e = std::move(m);
            continue;
        }
        if (atOp(".?")) {
            // M3: `x.?[i]` safe index and `x.?(args)` safe call.
            ast::Span osp = spanHere();
            advance();
            if (atPunct("[")) {
                advance();
                auto ix = std::make_unique<ast::Expr>();
                ix->kind = ast::ExKind::SafeIndex;
                ix->span = osp;
                ix->lhs = std::move(e);
                ix->rhs = parseExpr();
                expectPunct("]");
                e = std::move(ix);
                continue;
            }
            if (atPunct("(")) {
                advance();
                auto c = std::make_unique<ast::Expr>();
                c->kind = ast::ExKind::SafeCall;
                c->span = osp;
                c->lhs = std::move(e);
                while (!atPunct(")")) {
                    if (atPunct(",")) { advance(); continue; }
                    c->args.push_back(parseCallArg());
                    if (atPunct(",")) advance();
                    else break;
                }
                expectPunct(")");
                e = std::move(c);
                continue;
            }
            diags_.report(cur().line, cur().col, "expected '[' or '(' after '.?'");
            throw Abort("safecall");
        }
        if (atOp("?")) {
            if (ternaryQuestion()) break;               // c ? a : b handled by parseTernary
            advance();
            auto t = std::make_unique<ast::Expr>();
            t->kind = ast::ExKind::Try;
            t->span = spanHere();
            t->lhs = std::move(e);
            e = std::move(t);
            continue;
        }
        if (atOp("++") || atOp("--")) {                 // postfix x++ / x--
            std::string op = cur().text;
            ast::Span osp = spanHere();
            advance();
            e = makeIncrDecr(std::move(e), op, /*postfix=*/true, osp);
            continue;
        }
        break;
    }
    return e;
}

ast::ExprP Parser::parsePrimary() {
    if (++expressionDepth_ > kMaxNestingDepth) {
        --expressionDepth_;
        diags_.report(cur().line, cur().col,
                      "nesting too deep (maximum parser expression depth is 512)");
        throw Abort("expression-depth");
    }
    struct ExpressionDepthGuard {
        size_t& depth;
        ~ExpressionDepthGuard() { --depth; }
    } depthGuard{expressionDepth_};
    ast::Span sp = spanHere();
    const Token& t = cur();

    // comptime(expr): contextual keyword forcing compile-time evaluation.
    if (t.kind == Tok::Ident && t.text == "comptime" && atPunct("(", 1)) {
        advance();                                      // 'comptime'
        expectPunct("(");
        auto e = std::make_unique<ast::Expr>();
        e->kind = ast::ExKind::Comptime;
        e->span = sp;
        e->lhs = parseExpr();
        expectPunct(")");
        return e;
    }

    // match-expression: `match <subj> { case pat [if g] { body } ... }` yields
    // the trailing expression of the chosen arm's body. Expression matches also
    // accept Rust/Java-style `case pat -> expr`, `else -> expr`, and `yield`
    // inside a braced arm. Arrow/yield values are normalized to the same trailing
    // expression statement representation used by the existing runtime paths.
    if (t.kind == Tok::Ident && t.text == "match") {
        advance();
        auto e = std::make_unique<ast::Expr>();
        e->kind = ast::ExKind::Match;
        e->span = sp;
        e->lhs = parseExpr();                           // subject
        expectPunct("{");
        for (;;) {
            if (atPunct("}") || at(Tok::Eof)) break;
            ast::MatchArm arm;
            if (atIdent("else")) {
                advance();
                arm.pat = mkPat(ast::PatKind::Wild, spanHere());
            } else {
                expect(Tok::Ident, "'case'");
                arm.pat = parsePattern();
            }
            if (atIdent("if") || atIdent("where")) {
                advance();
                arm.guard = parseExpr();
            }
            if (atOp("->")) {
                advance();
                if (atPunct("{")) {
                    arm.body = parseBlock();
                    endBlock();
                } else {
                    auto value = parseExpr();
                    auto st = std::make_unique<ast::Stmt>();
                    st->kind = ast::StKind::ExprStmt;
                    st->span = value ? value->span : e->span;
                    if (value) st->exprs.push_back(std::move(value));
                    arm.body.push_back(std::move(st));
                }
                if (atPunct(";")) advance();
            } else {
                arm.body = parseBlock();
                endBlock();
            }
            // `yield E` is value syntax only in an expression arm. Normalize
            // the final yield so all existing checkers/backends see one arm
            // value and ordinary statements before it remain ordinary code.
            if (!arm.body.empty() && arm.body.back()->kind == ast::StKind::Yield) {
                auto yielded = std::move(arm.body.back());
                arm.body.pop_back();
                auto st = std::make_unique<ast::Stmt>();
                st->kind = ast::StKind::ExprStmt;
                st->span = yielded->span;
                if (!yielded->exprs.empty())
                    st->exprs.push_back(std::move(yielded->exprs.front()));
                arm.body.push_back(std::move(st));
            }
            e->matchArms.push_back(std::move(arm));
        }
        expectPunct("}");
        return e;
    }

    // Pipe topic `%`: a primary only inside a `|>` body (E-PIPE-TOPIC else).
    if (atOp("%")) {
        if (topicUse_.empty()) {
            diags_.report(t.line, t.col,
                          "E-PIPE-TOPIC: topic '%' is only valid in the body "
                          "of a pipe '|>'");
            throw Abort("pipe-topic");
        }
        advance();
        ++topicUse_.back();
        auto e = std::make_unique<ast::Expr>();
        e->kind = ast::ExKind::Topic;
        e->span = sp;
        return e;
    }

    switch (t.kind) {
        case Tok::Int:
        case Tok::Float: {
            advance();
            auto e = std::make_unique<ast::Expr>();
            e->kind = t.kind == Tok::Int ? ast::ExKind::Int : ast::ExKind::Float;
            e->text = t.text;
            e->span = spanOf(t);
            return e;
        }
        case Tok::Char: {
            advance();
            auto e = std::make_unique<ast::Expr>();
            e->kind = ast::ExKind::CharLit;
            e->text = t.text;
            e->span = spanOf(t);
            return e;
        }
        case Tok::StrNormal:
        case Tok::StrRaw:
        case Tok::StrByte:
        case Tok::StrC: {
            advance();
            auto e = std::make_unique<ast::Expr>();
            e->kind = ast::ExKind::Str;
            e->text = t.text;
            e->span = spanOf(t);
            e->flavor = t.kind == Tok::StrRaw     ? ast::StrFlavor::Raw
                      : t.kind == Tok::StrByte     ? ast::StrFlavor::Byte
                      : t.kind == Tok::StrC        ? ast::StrFlavor::C
                                                   : ast::StrFlavor::Normal;
            return e;
        }
        case Tok::FStringStart:
            break;                                      // handled below
        default:
            break;
    }

    if (t.kind == Tok::FStringStart) {
        advance();
        auto e = std::make_unique<ast::Expr>();
        e->kind = ast::ExKind::FString;
        e->span = sp;
        while (!at(Tok::FStringEnd) && !at(Tok::Eof)) {
            if (at(Tok::FStringText)) {
                const Token& tt = cur();
                ast::FStrPart part;
                part.isExpr = false;
                part.text = tt.text;
                e->parts.push_back(std::move(part));
                advance();
                continue;
            }
            if (at(Tok::FStringLBrace)) {
                advance();
                // gather tokens of the interpolation expression
                std::vector<Token> sub;
                int depth = 0;
                std::string spec;
                bool sawSpec = false;
                while (!at(Tok::Eof)) {
                    if (at(Tok::FStringRBrace) && depth == 0) break;
                    if (at(Tok::FStringColon) && depth == 0) { sawSpec = true; break; }
                    if (atPunct("{")) ++depth;
                    if (atPunct("}")) --depth;
                    sub.push_back(cur());
                    advance();
                }
                if (sawSpec) {
                    advance();                          // FStringColon
                    if (at(Tok::FStringSpec)) { spec = cur().text; advance(); }
                }
                expect(Tok::FStringRBrace, "'}' closing interpolation");
                sub.push_back(Token{});                 // Eof sentinel
                sub.back().kind = Tok::Eof;
                DiagEngine ignore;
                Parser subParser(sub, ignore);
                ast::FStrPart part;
                part.isExpr = true;
                part.expr = subParser.parseExpr();
                part.spec = spec;
                e->parts.push_back(std::move(part));
                continue;
            }
            diags_.report(cur().line, cur().col, "malformed f-string");
            advance();
        }
        if (at(Tok::FStringEnd)) advance();
        return e;
    }

    if (t.kind == Tok::Ident) {
        // `sizeof(<type>)` / `alignof(<type>)` -- operators over types, not
        // variable calls. Scalar spellings are baked to an int literal here
        // (the size/align table lives in sema/type.h). Aggregate spellings
        // (user structs/enums) cannot be sized at parse time, so they are
        // rewritten to a normal call to the `sizeof`/`alignof` builtin, whose
        // argument is the type name used as a type reference; the checker and
        // runtime resolve the layout.
        if (t.text == "sizeof" || t.text == "size_of" ||
            t.text == "alignof" || t.text == "align_of") {
            bool isAlign = t.text == "alignof" || t.text == "align_of";
            std::string builtin = isAlign ? "alignof" : "sizeof";
            advance();
            if (!atPunct("(")) {
                diags_.report(t.line, t.col,
                              "expected '(' after '" + t.text + "'");
                throw Abort("sizeof");
            }
            advance();                                   // consume '('
            ast::TypeP ty = parseType();
            if (ty && ty->kind == ast::TyKind::Name && !ty->name.empty()) {
                int n = isAlign ? sema::typeAlignBytes(ty->name)
                                : sema::typeSizeBytes(ty->name);
                if (n >= 0) {                            // scalar: bake a literal
                    if (!atPunct(")")) {
                        diags_.report(cur().line, cur().col,
                                      "expected ')' after " + t.text + " argument");
                        throw Abort("sizeof");
                    }
                    advance();                           // consume ')'
                    auto e = std::make_unique<ast::Expr>();
                    e->kind = ast::ExKind::Int;
                    e->text = std::to_string(n);
                    e->span = sp;
                    return e;
                }
                // Non-scalar type name: defer to the runtime builtin with the
                // name used as a type reference.
                if (!atPunct(")")) {
                    diags_.report(cur().line, cur().col,
                                  "expected ')' after " + t.text + " argument");
                    throw Abort("sizeof");
                }
                advance();                               // consume ')'
                auto callee = std::make_unique<ast::Expr>();
                callee->kind = ast::ExKind::Ident;
                callee->text = builtin;
                callee->span = sp;
                auto arg = std::make_unique<ast::Expr>();
                arg->kind = ast::ExKind::Ident;
                arg->text = ty->name;
                arg->span = sp;
                auto c = std::make_unique<ast::Expr>();
                c->kind = ast::ExKind::Call;
                c->span = sp;
                c->lhs = std::move(callee);
                ast::CallArg ca;
                ca.value = std::move(arg);
                c->args.push_back(std::move(ca));
                return c;
            }
            diags_.report(t.line, t.col,
                          t.text + "() expects a type name");
            throw Abort("sizeof");
        }
        if (t.text == "chan" && (atPunct("[", 1) || atPunct("(", 1))) {
            auto e = std::make_unique<ast::Expr>();
            e->kind = ast::ExKind::New;
            e->span = sp;
            e->newType = parseBaseType();               // consumes chan[T]; args via postfix
            return e;
        }
        if (t.text == "new") {
            advance();
            auto e = std::make_unique<ast::Expr>();
            e->kind = ast::ExKind::New;
            e->span = sp;
            e->newType = parseBaseType();
            return e;                                   // args attach via postfix call
        }
        if (isKeyword(t.text)) {
            // keywords valid as expressions here
            if (t.text == "none" || t.text == "None" || t.text == "true" ||
                t.text == "false" || t.text == "self") {
                advance();
                auto e = std::make_unique<ast::Expr>();
                e->kind = ast::ExKind::Ident;
                e->text = (t.text == "None") ? "none" : t.text;  // None == none
                e->span = spanOf(t);
                return e;
            }
            diags_.report(t.line, t.col,
                          "unexpected keyword '" + t.text + "' in expression");
            throw Abort("kwexpr");
        }
        advance();
        auto e = std::make_unique<ast::Expr>();
        e->kind = ast::ExKind::Ident;
        e->text = t.text;
        e->span = spanOf(t);
        return e;
    }

    if (atPunct("(")) {
        ast::ExprP lam;
        if (tryParseLambda(lam)) return lam;
        advance();
        if (atPunct(")")) {                             // () empty tuple
            advance();
            auto e = std::make_unique<ast::Expr>();
            e->kind = ast::ExKind::Tuple;
            e->span = sp;
            return e;
        }
        ast::ExprP first = parseExpr();
        if (atPunct(",")) {
            auto e = std::make_unique<ast::Expr>();
            e->kind = ast::ExKind::Tuple;
            e->span = sp;
            e->elems.push_back(std::move(first));
            while (atPunct(",")) {
                advance();
                if (atPunct(")")) break;
                e->elems.push_back(parseExpr());
            }
            expectPunct(")");
            return e;
        }
        expectPunct(")");
        if (first) first->paren = true;                 // explicit grouping
        return first;                                   // grouping
    }

    if (atPunct("[")) {
        advance();
        auto e = std::make_unique<ast::Expr>();
        e->kind = ast::ExKind::List;
        e->span = sp;
        // M3: `*expr` at element position is a spread (PEP 448/798).
        auto elem = [&]() -> ast::ExprP {
            // `**m` has no meaning in a list, and PEP 798 wants a dedicated
            // message rather than the bare "expected expression" the generic
            // path would emit on the `**` token.
            if (atOp("**")) {
                diags_.report(cur().line, cur().col,
                              "cannot unpack a mapping ('**') in a list; "
                              "build a dict with '{**m}' instead");
                throw Abort("listdblstar");
            }
            if (atOp("*")) {
                ast::Span es = spanHere();
                advance();
                auto s = std::make_unique<ast::Expr>();
                s->kind = ast::ExKind::Spread;
                s->span = es;
                s->lhs = parseExpr();
                return s;
            }
            return parseExpr();
        };
        if (!atPunct("]")) {
            ast::ExprP first = elem();
            if (atIdent("for")) {
                e = parseCompExpr(std::move(first));
                e->kind = ast::ExKind::ListComp;
            } else {
                e->elems.push_back(std::move(first));
                while (atPunct(",")) {
                    advance();
                    if (atPunct("]")) break;
                    e->elems.push_back(elem());
                }
            }
        }
        expectPunct("]");
        return e;
    }

    if (atPunct("{")) {
        advance();
        auto e = std::make_unique<ast::Expr>();
        e->span = sp;
        if (atPunct("}")) {                             // {} empty dict
            advance();
            e->kind = ast::ExKind::Dict;
            return e;
        }
        // M3: `*expr` / `**expr` at entry position is a spread (PEP 448/798).
        auto spread = [&](bool dbl) -> ast::ExprP {
            ast::Span es = spanHere();
            advance();
            auto s = std::make_unique<ast::Expr>();
            s->kind = ast::ExKind::Spread;
            s->span = es;
            s->doubleStar = dbl;
            s->lhs = parseExpr();
            return s;
        };
        auto dictVal = [&]() -> ast::ExprP {
            // Unpacking is only valid at entry position (`{**m}`, `{*s}`); a
            // leading `*`/`**` in a *value* is a dedicated syntax error rather
            // than silently parsing as the unary deref operator.
            if (atOp("*") || atOp("**")) {
                diags_.report(cur().line, cur().col,
                              "cannot unpack in a dict value; unpacking is "
                              "only valid as a whole entry ('{k: v, **m}')");
                throw Abort("dictvalstar");
            }
            return parseExpr();
        };
        auto dictRest = [&]() {
            while (atPunct(",")) {
                advance();
                if (atPunct("}")) break;
                if (atOp("**")) {
                    e->pairs.emplace_back(spread(true), nullptr);
                } else {
                    ast::ExprP k = parseExpr();
                    expectPunct(":");
                    e->pairs.emplace_back(std::move(k), dictVal());
                }
            }
        };
        auto setRest = [&]() {
            while (atPunct(",")) {
                advance();
                if (atPunct("}")) break;
                if (atOp("*")) e->elems.push_back(spread(false));
                else e->elems.push_back(parseExpr());
            }
        };
        if (atOp("**")) {                               // leading `**expr`
            ast::ExprP first = spread(true);
            if (atIdent("for")) {
                e = parseCompExpr(std::move(first));
                e->kind = ast::ExKind::DictComp;
            } else {
                e->kind = ast::ExKind::Dict;
                e->pairs.emplace_back(std::move(first), nullptr);
                dictRest();
            }
        } else if (atOp("*")) {                         // leading `*expr`
            ast::ExprP first = spread(false);
            if (atIdent("for")) {
                e = parseCompExpr(std::move(first));
                e->kind = ast::ExKind::SetComp;
            } else {
                e->kind = ast::ExKind::Set;
                e->elems.push_back(std::move(first));
                setRest();
            }
        } else {
            ast::ExprP firstKey = parseExpr();
            if (atPunct(":")) {
                advance();
                ast::ExprP firstVal = dictVal();
                if (atIdent("for")) {                   // {k: v for ...}
                    e = parseCompExpr(std::move(firstKey));
                    e->kind = ast::ExKind::DictComp;
                    e->value = std::move(firstVal);
                } else {
                    e->kind = ast::ExKind::Dict;
                    e->pairs.emplace_back(std::move(firstKey), std::move(firstVal));
                    dictRest();
                }
            } else if (atIdent("for")) {                // {e for ...}
                e = parseCompExpr(std::move(firstKey));
                e->kind = ast::ExKind::SetComp;
            } else {                                    // set display
                e->kind = ast::ExKind::Set;
                e->elems.push_back(std::move(firstKey));
                setRest();
            }
        }
        expectPunct("}");
        return e;
    }

    diags_.report(t.line, t.col, "expected expression, found '" + t.text + "'");
    throw Abort("primary");
}

} // namespace kirn
