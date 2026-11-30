#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../include/ast.h"
#include "../include/launcher.h"
#include "../include/tokens.h"
#include "../include/vector.h"
#include "../include/lib.h"

static void qualify_name(char* dest, size_t dest_size, const char* ns, const char* name);
static void qualify_var(char* dest, size_t dest_size, const char* ns, const char* name);

static ParserState g_parser_state;

ParserState* parser_state(void) { return &g_parser_state; }

static void release_package_tokens(void) {
    for (int i = 0; i < g_parser_state.package_token_count; i++)
        free(g_parser_state.package_tokens[i]);
    g_parser_state.package_token_count = 0;
    g_parser_state.imported_count = 0;
}

void parser_state_reset(void) {
    release_package_tokens();
    memset(&g_parser_state, 0, sizeof(g_parser_state));
}

static ASTNode* alloc_node(void) {
    ASTNode* node = (ASTNode*)calloc(1, sizeof(ASTNode));
    if (!node)
        raiseError("Memory allocation failed", "E0004");
    return node;
}

void free_ast(ASTNode* node) {
    if (!node)
        return;

    switch (node->type) {
        case NODE_BINARY_OP:
            free_ast(node->data.binary_op.left);
            free_ast(node->data.binary_op.right);
            break;
        case NODE_DEREF_ASSIGN:
            /* uses the binary_op layout: left = pointer expression, right = value */
            free_ast(node->data.binary_op.left);
            free_ast(node->data.binary_op.right);
            break;
        case NODE_UNARY_OP:
            free_ast(node->data.unary_op.operand);
            break;
        case NODE_INDEX:
            /* uses the reassign layout: name = base, value = index expression */
            free_ast(node->data.reassign.value);
            break;
        case NODE_REASSIGN:
            free_ast(node->data.reassign.value);
            break;
        case NODE_DECLARATION:
        case NODE_CONSTANT:
            free_ast(node->data.var_decl.value);
            break;
        case NODE_RETURN:
            free_ast(node->data.return_stmt.value);
            break;
        case NODE_SCHO:
            free_ast(node->data.scho_stmt.value);
            break;
        case NODE_CALL:
            for (int i = 0; i < node->data.fun_call.arg_count; i++)
                free_ast(node->data.fun_call.arguments[i]);
            free(node->data.fun_call.arguments);
            break;
        case NODE_REPEAT:
            for (int i = 0; i < node->data.repeat_stmt.count; i++)
                free_ast(node->data.repeat_stmt.statements[i]);
            free(node->data.repeat_stmt.statements);
            break;
        case NODE_WHILE:
            free_ast(node->data.while_stmt.condition);
            for (int i = 0; i < node->data.while_stmt.count; i++)
                free_ast(node->data.while_stmt.statements[i]);
            free(node->data.while_stmt.statements);
            break;
        case NODE_FOR:
            free_ast(node->data.for_stmt.init);
            free_ast(node->data.for_stmt.condition);
            free_ast(node->data.for_stmt.increment);
            for (int i = 0; i < node->data.for_stmt.count; i++)
                free_ast(node->data.for_stmt.statements[i]);
            free(node->data.for_stmt.statements);
            break;
        case NODE_IF:
            free_ast(node->data.if_stmt.condition);
            for (int i = 0; i < node->data.if_stmt.then_count; i++)
                free_ast(node->data.if_stmt.then_statements[i]);
            free(node->data.if_stmt.then_statements);
            free_ast(node->data.if_stmt.else_node);
            break;
        case NODE_FUN_DEF:
            free(node->data.fun_def.arguments);
            free_ast(node->data.fun_def.body);
            break;
        case NODE_PROGRAM:
            for (int i = 0; i < node->data.program.count; i++)
                free_ast(node->data.program.statements[i]);
            free(node->data.program.statements);
            break;
        default:
            break;
    }

    free(node);
}

static TypeSym* find_sym(const char* qualified) {
    ParserState* ps = parser_state();
    for (int i = 0; i < ps->sym_count; i++) {
        if (strcmp(ps->syms[i].name, qualified) == 0)
            return &ps->syms[i];
    }
    return NULL;
}

static TypeSym* add_sym(const char* qualified, int kind) {
    ParserState* ps = parser_state();
    TypeSym* s = find_sym(qualified);
    if (!s) {
        if (ps->sym_count >= PARSER_MAX_SYMS)
            raiseError("Too many type class members", "E1117");
        s = &ps->syms[ps->sym_count++];
        snprintf(s->name, sizeof(s->name), "%s", qualified);
    }
    s->kind = kind;
    s->value[0] = '\0';
    return s;
}

Token* peek(const Token* t, const int* c) { return (Token*)&t[*c]; }

Token* advance(const Token* t, int* c) {
    (*c)++;
    return (Token*)&t[(*c) - 1];
}

// `while cond:` / `if cond:` - the colon that may follow a block header is optional
static void skip_optional_colon(const Token* t, int* c) {
    if (peek(t, c)->type == TOKEN_COLON)
        advance(t, c);
}

static int add_overflow_long_long(long long a, long long b, long long* result) {
    if ((b > 0 && a > LLONG_MAX - b) || (b < 0 && a < LLONG_MIN - b)) {
        return 1;
    }
    *result = a + b;
    return 0;
}

static int sub_overflow_long_long(long long a, long long b, long long* result) {
    if ((b < 0 && a > LLONG_MAX + b) || (b > 0 && a < LLONG_MIN + b)) {
        return 1;
    }
    *result = a - b;
    return 0;
}

static int mul_overflow_long_long(long long a, long long b, long long* result) {
    if (a == 0 || b == 0) {
        *result = 0;
        return 0;
    }

    if (a == -1 && b == LLONG_MIN)
        return 1;
    if (b == -1 && a == LLONG_MIN)
        return 1;

    long long abs_a = a < 0 ? -a : a;
    long long abs_b = b < 0 ? -b : b;
    if (abs_a > LLONG_MAX / abs_b) {
        return 1;
    }

    *result = a * b;
    return 0;
}

// Fold a binary op over two literal operands, erroring out instead of
// overflowing. Operand strings may exceed the int range (float literals fold
// through their integer prefix), so parse and compute in long long.
static int fold_literals(TokenType op, const char* left, const char* right) {
    errno = 0;
    long long l = strtoll(left, NULL, 10);
    long long r = strtoll(right, NULL, 10);
    if (errno == ERANGE)
        raiseError("Integer literal out of range", "E0012");

    long long res = 0;
    int overflow = 0;
    switch (op) {
        case TOKEN_ADD:
            overflow = add_overflow_long_long(l, r, &res);
            break;
        case TOKEN_SUB:
            overflow = sub_overflow_long_long(l, r, &res);
            break;
        case TOKEN_STAR:
            overflow = mul_overflow_long_long(l, r, &res);
            break;
        case TOKEN_DIV:
            if (r == 0)
                raiseError("Compile-time division by zero detected", "E0005");
            res = l / r;
            break;
        case TOKEN_MODULO:
            if (r == 0)
                raiseError("Compile-time modulo by zero detected", "E0005");
            res = l % r;
            break;
        default:
            break;
    }
    if (overflow || res > INT_MAX || res < INT_MIN) {
        raiseError("Compile-time integer overflow", "E0012.1");
    }
    return (int)res;
}

static ASTNode* make_literal(const char* value) {
    ASTNode* node = alloc_node();
    node->type = NODE_LITERAL;
    snprintf(node->data.literal.value, sizeof(node->data.literal.value), "%s", value);
    return node;
}

static ASTNode* make_variable(const char* name) {
    ASTNode* node = alloc_node();
    node->type = NODE_VARIABLE;
    snprintf(node->data.literal.value, sizeof(node->data.literal.value), "%s", name);
    return node;
}

static ASTNode* make_binary(TokenType op, ASTNode* left, ASTNode* right) {
    ASTNode* node = alloc_node();
    node->type = NODE_BINARY_OP;
    node->data.binary_op.op = op;
    node->data.binary_op.left = left;
    node->data.binary_op.right = right;
    return node;
}

static ASTNode* make_reassign(const char* name, ASTNode* value) {
    ASTNode* node = alloc_node();
    node->type = NODE_REASSIGN;
    snprintf(node->data.reassign.name, sizeof(node->data.reassign.name), "%s", name);
    node->data.reassign.value = value;
    return node;
}

// `&operand` - operand must be a variable or an `x[i]` element
static ASTNode* make_addr_of(ASTNode* operand) {
    ASTNode* node = alloc_node();
    node->type = NODE_UNARY_OP;
    node->data.unary_op.op = TOKEN_AMPERSAND;
    node->data.unary_op.operand = operand;
    return node;
}

// `*ptr = value` (also produced for `text[i] = value`)
static ASTNode* make_deref_assign(ASTNode* ptr, ASTNode* value) {
    ASTNode* node = alloc_node();
    node->type = NODE_DEREF_ASSIGN;
    node->data.binary_op.op = TOKEN_ASSIGN;
    node->data.binary_op.left = ptr;
    node->data.binary_op.right = value;
    return node;
}

ASTNode* getPackage(char* name, ARGS_CONTEX* ctx) {
    for (int i = 0; i < g_parser_state.imported_count; i++) {
        if (strcmp(g_parser_state.imported[i], name) == 0) {
            ASTNode* empty = alloc_node();
            empty->type = NODE_PROGRAM;
            return empty;
        }
    }

    if (g_parser_state.imported_count >= MAX_PACKAGE_BUFFERS || g_parser_state.package_token_count >= MAX_PACKAGE_BUFFERS)
        raiseError("Too many imported packages", "E0034");

    snprintf(g_parser_state.imported[g_parser_state.imported_count++], sizeof(g_parser_state.imported[0]), "%s", name);

    char* file_path = getPackagePath(name);
    if (!file_path) {
        raiseError("Package not found", "E0032");
        return NULL;
    }

    char* code = get_file_contents(file_path);
    if (!code) {
        raiseError("File does not exist or cannot be read", "E0031");
        return NULL;
    }

    token_data_t* backup_token_data = get_token_data();
    if (!backup_token_data)
        raiseError("Missing variable. 'token_data'", "E0005");

    token_data_t* temp_token_data = (token_data_t*)malloc(sizeof(token_data_t));
    if (!temp_token_data)
        raiseError("Memory allocation failed!", "E0004");

    temp_token_data->tokens = NULL;
    temp_token_data->token_count = 0;
    temp_token_data->token_capacity = 0;
    temp_token_data->suppress_llvm_generation = 1;

    set_token_data(temp_token_data);

    TokenS content = tokenize(code, ctx, file_path);

    g_parser_state.package_tokens[g_parser_state.package_token_count++] = content.content;

    ASTNode* package = parse(content.content, content.count, ctx);

    free(temp_token_data);
    set_token_data(backup_token_data);
    free(code);

    return package;
}

static ASTNode* parse_string_assign(const Token* t, int* c, TypeSym* sym) {
    ParserState* ps = parser_state();

    if (peek(t, c)->type != TOKEN_ASSIGN)
        raiseError("Only '=' can be used on a char[] value", "E1125");
    advance(t, c);

    Token* v = peek(t, c);
    if (v->type == TOKEN_EXTL) {
        if (!ps->extl_active)
            raiseError("'extl' can only be used inside a type class", "E1121");
        snprintf(sym->value, sizeof(sym->value), "%s", ps->extl_value);
    } else if (v->type == TOKEN_QUOTE) {
        snprintf(sym->value, sizeof(sym->value), "%s", v->value);
    } else {
        raiseError("A char[] value can only be set from 'extl' or a string literal", "E1125");
    }
    advance(t, c);
    return NULL;
}

static ASTNode* parse_update(const Token* t, int* c, const char* ns, ARGS_CONTEX* ctx) {
    Token* current = peek(t, c);
    if (current->type != TOKEN_NAME) {
        raiseError("Expected variable name in assignment", "E0025");
        return NULL;
    }

    Token* name_token = advance(t, c);
    char qualified[64];
    qualify_var(qualified, sizeof(qualified), ns, name_token->value);

    TypeSym* sym = find_sym(qualified);
    if (sym) {
        if (!parser_state()->in_use_fn)
            raiseError("Type class members can only be changed inside the class", "E1124");
        if (sym->kind == SYM_STRING)
            return parse_string_assign(t, c, sym);
    }

    Token* op = peek(t, c);
    ASTNode* value = NULL;
    switch (op->type) {
        case TOKEN_INC:
            advance(t, c);
            value = make_binary(TOKEN_ADD, make_variable(qualified), make_literal("1"));
            break;
        case TOKEN_DEC:
            advance(t, c);
            value = make_binary(TOKEN_SUB, make_variable(qualified), make_literal("1"));
            break;
        case TOKEN_ASSIGN:
        case TOKEN_VAR_INFER:
            advance(t, c);
            value = parse_expression(t, c, ns, ctx);
            break;
        case TOKEN_ADD_ASSIGN:
            advance(t, c);
            value = make_binary(TOKEN_ADD, make_variable(qualified), parse_expression(t, c, ns, ctx));
            break;
        case TOKEN_SUB_ASSIGN:
            advance(t, c);
            value = make_binary(TOKEN_SUB, make_variable(qualified), parse_expression(t, c, ns, ctx));
            break;
        case TOKEN_STAR_ASSIGN:
            advance(t, c);
            value = make_binary(TOKEN_STAR, make_variable(qualified), parse_expression(t, c, ns, ctx));
            break;
        case TOKEN_DIV_ASSIGN:
            advance(t, c);
            value = make_binary(TOKEN_DIV, make_variable(qualified), parse_expression(t, c, ns, ctx));
            break;
        case TOKEN_MOD_ASSIGN:
            advance(t, c);
            value = make_binary(TOKEN_MODULO, make_variable(qualified), parse_expression(t, c, ns, ctx));
            break;
        default:
            raiseError("Expected assignment operator after name", "E0025");
            break;
    }

    return make_reassign(qualified, value);
}

static void qualify_name(char* dest, size_t dest_size, const char* ns, const char* name) {
    int n;
    if (ns != NULL && ns[0] != '\0' && strchr(name, '.') == NULL) {
        n = snprintf(dest, dest_size, "%s.%s", ns, name);
    } else {
        n = snprintf(dest, dest_size, "%s", name);
    }
    if (n < 0 || (size_t)n >= dest_size) {
        raiseError("Qualified name is too long", "E0011");
    }
}

static void qualify_var(char* dest, size_t dest_size, const char* ns, const char* name) {
    ParserState* ps = parser_state();
    for (int i = 0; i < ps->param_count; i++) {
        if (strcmp(ps->params[i], name) == 0) {
            int n = snprintf(dest, dest_size, "%s", name);
            if (n < 0 || (size_t)n >= dest_size)
                raiseError("Qualified name is too long", "E0011");
            return;
        }
    }

    qualify_name(dest, dest_size, ns, name);
}

static ClassDef* find_class(const char* ns, const char* name) {
    ParserState* ps = parser_state();
    char qualified[10 * 64];
    qualify_name(qualified, sizeof(qualified), ns, name);

    for (int i = 0; i < ps->class_def_count; i++) {
        if (strcmp(ps->class_defs[i].name, qualified) == 0)
            return &ps->class_defs[i];
    }

    return NULL;
}

static void reject_direct_class_access(const char* ns, const char* value) {
    const char* dot = strchr(value, '.');

    if (!dot)
        return;

    char prefix[64];
    size_t len = (size_t)(dot - value);

    if (len >= sizeof(prefix))
        return;

    memcpy(prefix, value, len);
    prefix[len] = '\0';

    if (find_class(ns, prefix))
        raiseError("A class must be instantiated before use (e.g. `val x := ClassName`)", "E1112");
}

// Parses `name[expr]`. The result is a NODE_INDEX that reuses the reassign
// layout: data.reassign.name = qualified base, data.reassign.value = index.
static ASTNode* parse_index(const Token* t, int* c, const char* ns, ARGS_CONTEX* ctx) {
    Token* name_token = advance(t, c);  // base name

    if (peek(t, c)->type != TOKEN_LBRACKET)
        raiseError("Expected '[' after name", "E0009");
    advance(t, c);

    ASTNode* index = parse_expression(t, c, ns, ctx);

    if (peek(t, c)->type != TOKEN_RBRACKET)
        raiseError("Expected ']' after index expression", "E0009");
    advance(t, c);

    ASTNode* node = alloc_node();
    node->type = NODE_INDEX;
    qualify_var(node->data.reassign.name, sizeof(node->data.reassign.name), ns, name_token->value);
    node->data.reassign.value = index;
    return node;
}

ASTNode* parse_unary(const Token* t, int* c, const char* ns, ARGS_CONTEX* ctx) {
    TokenType first = peek(t, c)->type;

    if (first == TOKEN_TILDE || first == TOKEN_SUB || first == TOKEN_ADD || first == TOKEN_STAR ||
        first == TOKEN_AMPERSAND) {
        Token* op_token = advance(t, c);

        ASTNode* operand = parse_unary(t, c, ns, ctx);

        if (op_token->type == TOKEN_AMPERSAND && operand->type != NODE_INDEX && operand->type != NODE_VARIABLE)
            raiseError("'&' needs a variable or an element such as `text[0]`", "E1134");

        ASTNode* unary_node = alloc_node();
        unary_node->type = NODE_UNARY_OP;
        unary_node->data.unary_op.op = op_token->type;  // TOKEN_STAR = dereference, TOKEN_AMPERSAND = address-of
        unary_node->data.unary_op.operand = operand;

        return unary_node;
    }

    return parse_primary(t, c, ns, ctx);
}

ASTNode* parse_multiplicative(const Token* t, int* c, const char* ns, ARGS_CONTEX* ctx) {
    ASTNode* left = parse_unary(t, c, ns, ctx);

    while (peek(t, c)->type == TOKEN_STAR || peek(t, c)->type == TOKEN_DIV || peek(t, c)->type == TOKEN_MODULO) {
        Token* op_token = advance(t, c);
        ASTNode* right = parse_unary(t, c, ns, ctx);

        if (left->type == NODE_LITERAL && right->type == NODE_LITERAL) {
            int res = fold_literals(op_token->type, left->data.literal.value, right->data.literal.value);

            snprintf(left->data.literal.value, sizeof(left->data.literal.value), "%d", res);

            free(right);
            continue;
        }

        left = make_binary(op_token->type, left, right);
    }
    return left;
}

ASTNode* parse_additive(const Token* t, int* c, const char* ns, ARGS_CONTEX* ctx) {
    ASTNode* left = parse_multiplicative(t, c, ns, ctx);

    while (peek(t, c)->type == TOKEN_ADD || peek(t, c)->type == TOKEN_SUB) {
        Token* op_token = advance(t, c);
        ASTNode* right = parse_multiplicative(t, c, ns, ctx);

        if (left->type == NODE_LITERAL && right->type == NODE_LITERAL) {
            int res = fold_literals(op_token->type, left->data.literal.value, right->data.literal.value);

            snprintf(left->data.literal.value, sizeof(left->data.literal.value), "%d", res);

            free(right);
            continue;
        }

        left = make_binary(op_token->type, left, right);
    }
    return left;
}

ASTNode* parse_primary(const Token* t, int* c, const char* ns, ARGS_CONTEX* ctx) {
    Token* current = peek(t, c);

    if (current->type == TOKEN_L_INT || current->type == TOKEN_L_FLOAT || current->type == TOKEN_QUOTE) {
        ASTNode* node = alloc_node();

        node->type = NODE_LITERAL;
        Token* lit_token = advance(t, c);
        snprintf(node->data.literal.value, sizeof(node->data.literal.value), "%s", lit_token->value);
        if (current->type == TOKEN_L_INT) {
            errno = 0;
            long long v = strtoll(lit_token->value, NULL, 10);
            if (errno == ERANGE || v > INT_MAX) {
                raiseError("Integer literal out of range", "E0012");
            }
        }
        return node;
    }

    if (current->type == TOKEN_EXTL) {
        ParserState* ps = parser_state();
        if (!ps->extl_active)
            raiseError("'extl' can only be used inside a type class", "E1121");
        if (ps->extl_type == TOKEN_QUOTE)
            raiseError("A char[] 'extl' can only be assigned to a char[] member", "E1125");
        advance(t, c);
        return make_literal(ps->extl_value);
    }

    if (current->type == TOKEN_NAME && strcmp(current->value, "sizeof") == 0 &&
        ((Token*)&t[*c + 1])->type == TOKEN_LPAREN) {
        advance(t, c);
        advance(t, c);

        Token* arg = peek(t, c);
        if (arg->type != TOKEN_NAME)
            raiseError("Expected a name inside sizeof()", "E1126");
        advance(t, c);

        char qualified[64];
        qualify_var(qualified, sizeof(qualified), ns, arg->value);
        TypeSym* sym = find_sym(qualified);
        if (!sym || sym->kind != SYM_STRING)
            raiseError("sizeof() only works on char[] type class members for now", "E1126");

        if (peek(t, c)->type != TOKEN_RPAREN)
            raiseError("Expected ')' after sizeof argument", "E0009");
        advance(t, c);

        char buf[32];
        snprintf(buf, sizeof(buf), "%zu", strlen(sym->value));
        return make_literal(buf);
    }

    // `text[i]` / `ptr[i]`
    if (current->type == TOKEN_NAME && ((Token*)&t[*c + 1])->type == TOKEN_LBRACKET)
        return parse_index(t, c, ns, ctx);

    if (current->type == TOKEN_NAME) {
        ASTNode* node = alloc_node();

        Token* var_token = advance(t, c);
        reject_direct_class_access(ns, var_token->value);

        if (peek(t, c)->type == TOKEN_LPAREN) {
            advance(t, c);
            node->type = NODE_CALL;
            node->data.fun_call.returnType[0] = '\0';
            node->data.fun_call.arguments = NULL;
            node->data.fun_call.arg_count = 0;
            qualify_name(node->data.fun_call.name, sizeof(node->data.fun_call.name), ns, var_token->value);

            if (peek(t, c)->type != TOKEN_RPAREN) {
                int arg_capacity = 4;
                node->data.fun_call.arguments = (ASTNode**)malloc(sizeof(ASTNode*) * arg_capacity);
                if (!node->data.fun_call.arguments)
                    raiseError("Memory allocation failed", "E0004");

                while (peek(t, c)->type != TOKEN_RPAREN && peek(t, c)->type != TOKEN_EOF) {
                    if (node->data.fun_call.arg_count >= arg_capacity) {
                        arg_capacity *= 2;
                        ASTNode** tmp =
                            (ASTNode**)realloc(node->data.fun_call.arguments, sizeof(ASTNode*) * arg_capacity);
                        if (!tmp)
                            raiseError("Memory allocation failed", "E0004");
                        node->data.fun_call.arguments = tmp;
                    }

                    ASTNode* arg = parse_expression(t, c, ns, ctx);
                    node->data.fun_call.arguments[node->data.fun_call.arg_count++] = arg;

                    if (peek(t, c)->type == TOKEN_COMMA) {
                        advance(t, c);
                    } else {
                        break;
                    }
                }
            }

            if (peek(t, c)->type == TOKEN_RPAREN) {
                advance(t, c);
            } else {
                raiseError("Expected ')' after function call", "E0009");
            }
            return node;
        }

        node->type = NODE_VARIABLE;
        qualify_var(node->data.literal.value, sizeof(node->data.literal.value), ns, var_token->value);

        TypeSym* sym = find_sym(node->data.literal.value);
        if (sym && sym->kind == SYM_STRING)
            raiseError("char[] values can't be read as a whole; index them (`text[i]`, `&text[0]`) or use sizeof()",
                       "E1130");
        return node;

    } else if (current->type == TOKEN_REPEAT) {
        return parse_repeat(t, c, ns, ctx);
    } else if (current->type == TOKEN_ELSE || current->type == TOKEN_IF || current->type == TOKEN_ELSEIF) {
        return parse_if(t, c, ns, ctx);
    } else if (current->type == TOKEN_WHILE) {
        return parse_while(t, c, ns, ctx);
    } else if (current->type == TOKEN_FOR) {
        return parse_for(t, c, ns, ctx);
    } else if (current->type == TOKEN_IMPORT) {
        advance(t, c);
        return getPackage(advance(t, c)->value, ctx);
    } else if (current->type == TOKEN_FUN) {
        raiseError("Unexpected token: function definitions must be parsed at the top level", "E0009");
        return NULL;
    } else if (current->type == TOKEN_CLASS) {
        raiseError("Unexpected token: class defenitions must be parsed at the top level", "E1111");
        return NULL;
    }

    printf("Val: %s\n", current->value);

    raiseError("Unexpected token: expected a variable or literal expression", "E0001:1");
    return NULL;
}

ASTNode* parse_expression(const Token* t, int* c, const char* ns, ARGS_CONTEX* ctx) {
    ASTNode* left = parse_equality(t, c, ns, ctx);

    while (peek(t, c)->type == TOKEN_AMPERSAND || peek(t, c)->type == TOKEN_PIPE || peek(t, c)->type == TOKEN_CARET) {
        Token* op_token = advance(t, c);
        ASTNode* right = parse_equality(t, c, ns, ctx);

        left = make_binary(op_token->type, left, right);
    }
    return left;
}

ASTNode* parse_relational(const Token* t, int* c, const char* ns, ARGS_CONTEX* ctx) {
    ASTNode* left = parse_additive(t, c, ns, ctx);

    while (peek(t, c)->type == TOKEN_LT || peek(t, c)->type == TOKEN_GT || peek(t, c)->type == TOKEN_LE ||
           peek(t, c)->type == TOKEN_GE) {
        Token* op_token = advance(t, c);
        ASTNode* right = parse_additive(t, c, ns, ctx);

        left = make_binary(op_token->type, left, right);
    }
    return left;
}

ASTNode* parse_equality(const Token* t, int* c, const char* ns, ARGS_CONTEX* ctx) {
    ASTNode* left = parse_relational(t, c, ns, ctx);
    while (peek(t, c)->type == TOKEN_EQUAL || peek(t, c)->type == TOKEN_NE) {
        Token* op_token = advance(t, c);
        ASTNode* right = parse_relational(t, c, ns, ctx);

        left = make_binary(op_token->type, left, right);
    }
    return left;
}

// Chooses the declared type of `val x := expr`: pointers are inferred from `&...`
static void infer_decl_type(ASTNode* result) {
    ASTNode* v = result->data.var_decl.value;

    if (v && v->type == NODE_UNARY_OP && v->data.unary_op.op == TOKEN_AMPERSAND) {
        if (v->data.unary_op.operand->type == NODE_INDEX)
            strcpy(result->data.var_decl.type, "char*");
        else
            strcpy(result->data.var_decl.type, "int*");
    } else if (v && v->type == NODE_LITERAL && strchr(v->data.literal.value, '.') != NULL) {
        strcpy(result->data.var_decl.type, "float");
    } else {
        strcpy(result->data.var_decl.type, "int");
    }
}

ASTNode* parse_statement(const Token* t, int* c, const char* ns, ARGS_CONTEX* ctx) {
    Token* current = peek(t, c);

    if (current->type == TOKEN_PACKAGE) {
        advance(t, c);

        if (peek(t, c)->type != TOKEN_NAME) {
            raiseError("Expected package name after 'package:'", "E0009");
            return NULL;
        }

        advance(t, c);
        return NULL;
    }

    if (current->type == TOKEN_VAR_DEF) {
        ASTNode* result = alloc_node();

        result->type = NODE_DECLARATION;
        advance(t, c);

        if (peek(t, c)->type == TOKEN_NAME) {
            Token* name_token = advance(t, c);

            qualify_name(result->data.var_decl.name, sizeof(result->data.var_decl.name), ns, name_token->value);
        } else {
            raiseError("Missing variable name after 'val'", "E0005");
        }

        if (peek(t, c)->type == TOKEN_VAR_INFER) {
            advance(t, c);
            result->data.var_decl.value = parse_expression(t, c, ns, ctx);

            infer_decl_type(result);
        } else {
            raiseError("Missing ':=' in variable declaration", "E0006");
        }

        if (result->data.var_decl.value)
            return result;

        free_ast(result);
        return NULL;
    } else if (current->type == TOKEN_INT || current->type == TOKEN_FLOAT || current->type == TOKEN_CHAR) {
        ASTNode* result = alloc_node();

        result->type = NODE_DECLARATION;

        advance(t, c);

        // `char* p`, `int* p`
        int is_pointer = 0;
        if (peek(t, c)->type == TOKEN_STAR) {
            if (current->type == TOKEN_FLOAT)
                raiseError("Pointers to float are not supported yet", "E1135");
            is_pointer = 1;
            advance(t, c);
        }

        if (is_pointer) {
            strcpy(result->data.var_decl.type, current->type == TOKEN_CHAR ? "char*" : "int*");
        } else if (current->type == TOKEN_INT || current->type == TOKEN_CHAR) {
            strcpy(result->data.var_decl.type, "int");
        } else if (current->type == TOKEN_FLOAT) {
            strcpy(result->data.var_decl.type, "float");
        }

        if (peek(t, c)->type == TOKEN_NAME) {
            Token* name_token = advance(t, c);

            qualify_name(result->data.var_decl.name, sizeof(result->data.var_decl.name), ns, name_token->value);
        } else {
            raiseError("Missing variable name after type", "E0005");
        }

        if (peek(t, c)->type == TOKEN_ASSIGN) {
            advance(t, c);
        } else {
            raiseError("Missing '=' in variable declaration", "E0006");
        }

        result->data.var_decl.value = parse_expression(t, c, ns, ctx);
        return result;
    } else if (current->type == TOKEN_CONST) {
        ASTNode* result = alloc_node();

        result->type = NODE_CONSTANT;
        advance(t, c);

        if (peek(t, c)->type == TOKEN_NAME) {
            Token* name_token = advance(t, c);

            qualify_name(result->data.var_decl.name, sizeof(result->data.var_decl.name), ns, name_token->value);
        } else {
            raiseError("Missing variable name after 'const'", "E0005");
        }

        if (peek(t, c)->type == TOKEN_VAR_INFER) {
            advance(t, c);
        } else {
            raiseError("Missing '=' (or :=) in variable declaration", "E0006");
        }

        result->data.var_decl.value = parse_expression(t, c, ns, ctx);
        return result;
    }

    else if (current->type == TOKEN_RETURN) {
        ASTNode* result = alloc_node();

        result->type = NODE_RETURN;
        advance(t, c);

        result->data.return_stmt.value = parse_expression(t, c, ns, ctx);
        return result;
    }

    else if (current->type == TOKEN_NAME) {
        Token* next = (Token*)&t[*c + 1];

        if (next->type == TOKEN_NAME) {
            ClassDef* tc = find_class(ns, current->value);
            if (tc && tc->is_type)
                raiseError("Type class values can only be declared at the top level or inside a namespace",
                           "E1128");
        }

        // `text[i] = value`
        if (next->type == TOKEN_LBRACKET) {
            ASTNode* target = parse_index(t, c, ns, ctx);

            if (peek(t, c)->type == TOKEN_ASSIGN) {
                advance(t, c);
                ASTNode* value = parse_expression(t, c, ns, ctx);
                return make_deref_assign(make_addr_of(target), value);
            }

            // not an assignment: it is just an element used as an expression statement
            return target;
        }

        if (next->type == TOKEN_ASSIGN || next->type == TOKEN_VAR_INFER || next->type == TOKEN_ADD_ASSIGN ||
            next->type == TOKEN_SUB_ASSIGN || next->type == TOKEN_STAR_ASSIGN || next->type == TOKEN_DIV_ASSIGN ||
            next->type == TOKEN_MOD_ASSIGN || next->type == TOKEN_INC || next->type == TOKEN_DEC) {
            return parse_update(t, c, ns, ctx);
        }

        return parse_expression(t, c, ns, ctx);
    }

    // `*ptr = value`
    else if (current->type == TOKEN_STAR) {
        advance(t, c);
        ASTNode* ptr = parse_unary(t, c, ns, ctx);

        if (peek(t, c)->type != TOKEN_ASSIGN)
            raiseError("Expected '=' after a dereferenced pointer", "E0025");
        advance(t, c);

        ASTNode* value = parse_expression(t, c, ns, ctx);
        return make_deref_assign(ptr, value);
    }

    else if (current->type == TOKEN_SCHO) {
        ASTNode* result = alloc_node();

        result->type = NODE_SCHO;
        advance(t, c);

        if (peek(t, c)->type == TOKEN_LPAREN) {
            advance(t, c);
        } else {
            raiseError("Missing '(' after 'scho' function", "E0007.1");
        }

        result->data.scho_stmt.value = parse_expression(t, c, ns, ctx);

        if (peek(t, c)->type == TOKEN_RPAREN) {
            advance(t, c);
        } else {
            raiseError("Missing ')' after function expression", "E0007.2");
        }

        return result;
    } else if (current->type == TOKEN_NEWLINE) {
        advance(t, c);
        return NULL;
    } else if (current->type == TOKEN_REPEAT) {
        return parse_repeat(t, c, ns, ctx);
    } else if (current->type == TOKEN_IF) {
        return parse_if(t, c, ns, ctx);
    } else if (current->type == TOKEN_WHILE) {
        return parse_while(t, c, ns, ctx);
    } else if (current->type == TOKEN_FOR) {
        return parse_for(t, c, ns, ctx);
    } else {
        return parse_expression(t, c, ns, ctx);
    }
}

ASTNode* parse_repeat(const Token* t, int* c, const char* ns, ARGS_CONTEX* ctx) {
    advance(t, c);

    Token* value_token = peek(t, c);
    if (value_token->type != TOKEN_L_INT)
        raiseError("Expected integer after 'repeat'", "E0009");
    advance(t, c);

    ASTNode* newNode = alloc_node();
    newNode->type = NODE_REPEAT;

    errno = 0;
    long long repeat_count = strtoll(value_token->value, NULL, 10);
    if (errno == ERANGE || repeat_count > 1000000) {
        raiseError("Repeat count too large (max 1000000)", "E0013");
    }
    newNode->data.repeat_stmt.repeat_count = (int)repeat_count;

    int rep_capacity = 10;
    newNode->data.repeat_stmt.count = 0;
    newNode->data.repeat_stmt.statements = (ASTNode**)malloc(sizeof(ASTNode*) * rep_capacity);
    if (!newNode->data.repeat_stmt.statements)
        raiseError("Memory allocation failed", "E0004");

    while (peek(t, c)->type != TOKEN_END && peek(t, c)->type != TOKEN_EOF) {
        ASTNode* inner = parse_statement(t, c, ns, ctx);
        if (inner != NULL) {
            if (newNode->data.repeat_stmt.count >= rep_capacity) {
                rep_capacity *= 2;
                ASTNode** tmp =
                    (ASTNode**)realloc(newNode->data.repeat_stmt.statements, sizeof(ASTNode*) * rep_capacity);
                if (!tmp) {
                    free(newNode->data.repeat_stmt.statements);
                    free(newNode);
                    raiseError("Memory allocation failed while expanding repeat statements", "E0004");
                }
                newNode->data.repeat_stmt.statements = tmp;
            }
            newNode->data.repeat_stmt.statements[newNode->data.repeat_stmt.count++] = inner;
        }
    }

    if (peek(t, c)->type == TOKEN_END) {
        advance(t, c);
    } else {
        raiseError("Unexpected end of file: missing 'end' for repeat block", "E0010.1");
    }

    return newNode;
}

// Collect statements until `end` (or EOF). On success the trailing `end`
// has been consumed and the array is returned; `out_count` receives its size.
static ASTNode** parse_block_statements(const Token* t, int* c, const char* ns, int* out_count, const char* error_msg,
                                        ARGS_CONTEX* ctx) {
    int cap = 8;
    int count = 0;
    ASTNode** statements = (ASTNode**)malloc(sizeof(ASTNode*) * cap);
    if (!statements)
        raiseError("Memory allocation failed", "E0004");

    while (peek(t, c)->type != TOKEN_END && peek(t, c)->type != TOKEN_EOF) {
        ASTNode* inner = parse_statement(t, c, ns, ctx);
        if (inner != NULL) {
            if (count >= cap) {
                cap *= 2;
                ASTNode** tmp = (ASTNode**)realloc(statements, sizeof(ASTNode*) * cap);
                if (!tmp) {
                    free(statements);
                    raiseError("Memory allocation failed while expanding block statements", "E0004");
                }
                statements = tmp;
            }
            statements[count++] = inner;
        }
    }

    if (peek(t, c)->type == TOKEN_END) {
        advance(t, c);
    } else {
        free(statements);
        raiseError("Unexpected end of file: missing 'end' for block", (char*)error_msg);
    }

    *out_count = count;
    return statements;
}

ASTNode* parse_while(const Token* t, int* c, const char* ns, ARGS_CONTEX* ctx) {
    advance(t, c);  // consume 'while'

    ASTNode* node = alloc_node();
    node->type = NODE_WHILE;
    node->data.while_stmt.condition = NULL;

    ASTNode* condition = NULL;
    if (peek(t, c)->type == TOKEN_LPAREN) {
        advance(t, c);
        condition = parse_expression(t, c, ns, ctx);
        if (peek(t, c)->type == TOKEN_RPAREN) {
            advance(t, c);
        } else {
            raiseError("Missing ')' after while condition", "E0023.2");
        }
    } else {
        condition = parse_expression(t, c, ns, ctx);
    }
    node->data.while_stmt.condition = condition;

    skip_optional_colon(t, c);  // `while cond:`

    node->data.while_stmt.statements = parse_block_statements(t, c, ns, &node->data.while_stmt.count, "E0010.2", ctx);

    return node;
}

ASTNode* parse_for(const Token* t, int* c, const char* ns, ARGS_CONTEX* ctx) {
    advance(t, c);  // consume 'for'

    ASTNode* node = alloc_node();
    node->type = NODE_FOR;
    node->data.for_stmt.init = NULL;
    node->data.for_stmt.condition = NULL;
    node->data.for_stmt.increment = NULL;

    Token* current = peek(t, c);

    // Modern for: `for entry in list` - iterates the loop variable from 0
    // while it is smaller than the value of the given expression.
    if (current->type == TOKEN_NAME && ((Token*)&t[*c + 1])->type == TOKEN_IN) {
        Token* var_token = advance(t, c);  // consume loop variable name
        advance(t, c);                     // consume 'in'

        char qualified[64];
        qualify_name(qualified, sizeof(qualified), ns, var_token->value);

        ASTNode* list_value = parse_expression(t, c, ns, ctx);

        ASTNode* init = alloc_node();
        init->type = NODE_DECLARATION;
        strcpy(init->data.var_decl.name, qualified);
        init->data.var_decl.value = make_literal("0");

        node->data.for_stmt.init = init;
        node->data.for_stmt.condition = make_binary(TOKEN_LT, make_variable(qualified), list_value);
        node->data.for_stmt.increment =
            make_reassign(qualified, make_binary(TOKEN_ADD, make_variable(qualified), make_literal("1")));
    }
    // Classic for: `for int i=0; i<10; i++` or `for i=0; i<10; i=i+1`
    else if (current->type == TOKEN_INT || current->type == TOKEN_VAR_DEF || current->type == TOKEN_CONST ||
             current->type == TOKEN_NAME) {
        ASTNode* init = NULL;

        if (current->type == TOKEN_INT) {
            advance(t, c);
            Token* name_token = peek(t, c);
            if (name_token->type != TOKEN_NAME)
                raiseError("Missing variable name after 'int'", "E0005");
            advance(t, c);
            if (peek(t, c)->type != TOKEN_ASSIGN)
                raiseError("Missing '=' in for-loop init", "E0006");
            advance(t, c);

            init = alloc_node();
            init->type = NODE_DECLARATION;
            qualify_name(init->data.var_decl.name, sizeof(init->data.var_decl.name), ns, name_token->value);
            init->data.var_decl.value = parse_expression(t, c, ns, ctx);
        } else if (current->type == TOKEN_VAR_DEF || current->type == TOKEN_CONST) {
            advance(t, c);
            Token* name_token = peek(t, c);
            if (name_token->type != TOKEN_NAME)
                raiseError("Missing variable name after 'val'", "E0005");
            advance(t, c);
            if (peek(t, c)->type != TOKEN_VAR_INFER)
                raiseError("Missing ':=' in for-loop init", "E0006");
            advance(t, c);

            init = alloc_node();
            init->type = NODE_DECLARATION;
            qualify_name(init->data.var_decl.name, sizeof(init->data.var_decl.name), ns, name_token->value);
            init->data.var_decl.value = parse_expression(t, c, ns, ctx);
        } else {  // TOKEN_NAME
            init = parse_update(t, c, ns, ctx);
        }
        node->data.for_stmt.init = init;

        if (peek(t, c)->type != TOKEN_SEMICOLON)
            raiseError("Expected ';' after for-loop init", "E0026");
        advance(t, c);

        node->data.for_stmt.condition = parse_expression(t, c, ns, ctx);

        if (peek(t, c)->type != TOKEN_SEMICOLON)
            raiseError("Expected ';' after for-loop condition", "E0026");
        advance(t, c);

        node->data.for_stmt.increment = parse_update(t, c, ns, ctx);
    } else {
        raiseError("Expected loop header after 'for'", "E0024");
    }

    skip_optional_colon(t, c);  // `for ...:`

    node->data.for_stmt.statements = parse_block_statements(t, c, ns, &node->data.for_stmt.count, "E0010.3", ctx);

    return node;
}

static ASTNode* parse_function(const Token* tokens, int* c, const char* ns, ARGS_CONTEX* ctx) {
    advance(tokens, c);  // consume 'fun'

    ASTNode* funNode = alloc_node();
    funNode->type = NODE_FUN_DEF;

    Token* name_token = peek(tokens, c);
    if (name_token->type != TOKEN_NAME)
        raiseError("Expected identifier after 'fun'", "E0009");

    qualify_name(funNode->data.fun_def.name, sizeof(funNode->data.fun_def.name), ns, name_token->value);
    advance(tokens, c);  // consume name

    funNode->data.fun_def.arguments = NULL;
    if (peek(tokens, c)->type == TOKEN_LPAREN) {
        advance(tokens, c);  // consume '('
        fun_args* arguments = NULL;
        int arg_count = 0;

        if (peek(tokens, c)->type != TOKEN_RPAREN) {
            arguments = (fun_args*)malloc(sizeof(fun_args) * 100);
            if (!arguments)
                raiseError("Memory allocation failed", "E0004");
            for (int i = 0; i < 100; i++) {
                arguments[i].name[0] = '\0';
                arguments[i].type[0] = '\0';
            }

            char next = 't';  // t -> type, n -> name, c -> comma
            fun_args newarg;
            while (peek(tokens, c)->type != TOKEN_RPAREN && peek(tokens, c)->type != TOKEN_EOF) {
                if (next == 't') {
                    TokenType type_token = peek(tokens, c)->type;
                    if (type_token != TOKEN_NAME && type_token != TOKEN_INT && type_token != TOKEN_FLOAT &&
                        type_token != TOKEN_CHAR) {
                        raiseError("Expected parameter type", "E0009");
                    }
                    strcpy(newarg.type, peek(tokens, c)->value);
                    next = 'n';
                    advance(tokens, c);
                } else if (next == 'n') {
                    // pointer parameter: `char* p` -> type "char*"
                    if (peek(tokens, c)->type == TOKEN_STAR) {
                        if (strcmp(newarg.type, "char") != 0 && strcmp(newarg.type, "int") != 0)
                            raiseError("Only char* and int* parameters are supported", "E1135");
                        strcat(newarg.type, "*");
                        advance(tokens, c);
                        continue;
                    }
                    if (peek(tokens, c)->type != TOKEN_NAME)
                        raiseError("Expected parameter name", "E0009");
                    strcpy(newarg.name, peek(tokens, c)->value);
                    advance(tokens, c);
                    arguments[arg_count++] = newarg;
                    next = 'c';
                } else if (peek(tokens, c)->type == TOKEN_COMMA) {
                    advance(tokens, c);
                    if (arg_count >= 100)
                        raiseError("Too many function parameters", "E0008");
                    next = 't';
                } else {
                    raiseError("Invalid function parameter list", "E0009");
                }
            }
        }

        if (peek(tokens, c)->type == TOKEN_RPAREN) {
            advance(tokens, c);
            funNode->data.fun_def.arguments = arguments;

            ParserState* ps = parser_state();
            ps->param_count = 0;
            for (int i = 0; i < arg_count && i < PARSER_MAX_PARAMS; i++) {
                snprintf(ps->params[i], sizeof(ps->params[i]), "%s", arguments[i].name);
                ps->param_count++;
            }
        } else {
            if (arguments)
                free(arguments);
            raiseError("Unterminated parameter list", "E0009");
        }
    } else {
        raiseError("Expected parenthesis", "E0009");
    }

    // optional return type
    if (peek(tokens, c)->type == TOKEN_NAME || peek(tokens, c)->type == TOKEN_L_INT ||
        peek(tokens, c)->type == TOKEN_L_FLOAT) {
        Token* rt = advance(tokens, c);
        strcpy(funNode->data.fun_def.returnType, rt->value);
    } else if (peek(tokens, c)->type == TOKEN_INT || peek(tokens, c)->type == TOKEN_CHAR) {
        int is_char = (peek(tokens, c)->type == TOKEN_CHAR);
        advance(tokens, c);
        if (peek(tokens, c)->type == TOKEN_STAR) {  // `char*` / `int*` return type
            advance(tokens, c);
            strcpy(funNode->data.fun_def.returnType, is_char ? "char*" : "int*");
        } else {
            strcpy(funNode->data.fun_def.returnType, "int");
        }
    } else if (peek(tokens, c)->type == TOKEN_FLOAT) {
        advance(tokens, c);
        strcpy(funNode->data.fun_def.returnType, "float");
    } else {
        funNode->data.fun_def.returnType[0] = '\0';
    }

    // parse function body into a program node until END
    ASTNode* body = alloc_node();
    body->type = NODE_PROGRAM;
    body->data.program.count = 0;
    int body_capacity = 8;
    body->data.program.statements = (ASTNode**)malloc(sizeof(ASTNode*) * body_capacity);
    if (!body->data.program.statements)
        raiseError("Memory allocation failed", "E0004");

    while (peek(tokens, c)->type != TOKEN_END && peek(tokens, c)->type != TOKEN_EOF) {
        ASTNode* inner = parse_statement(tokens, c, ns, ctx);
        if (inner != NULL) {
            if (body->data.program.count >= body_capacity) {
                body_capacity *= 2;
                ASTNode** tmp = (ASTNode**)realloc(body->data.program.statements, sizeof(ASTNode*) * body_capacity);
                if (!tmp) {
                    free(body->data.program.statements);
                    free(body);
                    raiseError("Memory allocation failed while expanding function body", "E0004");
                }
                body->data.program.statements = tmp;
            }
            body->data.program.statements[body->data.program.count++] = inner;
        }
    }

    if (peek(tokens, c)->type == TOKEN_END) {
        advance(tokens, c);
    } else {
        raiseError("Unexpected end of file: missing 'end' for function", "E0010");
    }

    parser_state()->param_count = 0;

    funNode->data.fun_def.body = body;
    return funNode;
}

// Appends `member` to a class member list, growing it when needed.
static void class_push(ASTNode* program, int* cap, ASTNode* member) {
    if (program->data.program.count >= *cap) {
        *cap *= 2;
        ASTNode** tmp = (ASTNode**)realloc(program->data.program.statements, sizeof(ASTNode*) * (*cap));
        if (!tmp) {
            free(program->data.program.statements);
            free(program);
            raiseError("Memory allocation failed while expanding class members", "E0004");
        }
        program->data.program.statements = tmp;
    }
    program->data.program.statements[program->data.program.count++] = member;
}

static ASTNode* parse_type_member(const Token* t, int* c, const char* class_ns, int is_extl) {
    ParserState* ps = parser_state();
    advance(t, c);  // consume 'extl' / 'impl'

    Token* type_tok = peek(t, c);
    const char* base = "int";
    if (type_tok->type == TOKEN_INT || type_tok->type == TOKEN_CHAR) {
        base = "int";
    } else if (type_tok->type == TOKEN_FLOAT) {
        base = "float";
    } else {
        raiseError("Expected a type (int, float or char[]) after 'extl'/'impl'", "E1118");
    }
    advance(t, c);

    int list_count = 0;
    while (peek(t, c)->type == TOKEN_TYPEIS_LIST) {
        list_count++;
        advance(t, c);
    }
    if (list_count > 1 || (list_count == 1 && type_tok->type != TOKEN_CHAR))
        raiseError("Only char[] is supported as an array type for now", "E1118");

    Token* name_tok = peek(t, c);
    if (name_tok->type != TOKEN_NAME)
        raiseError("Expected a member name", "E0005");
    advance(t, c);

    char qualified[10 * 64];
    qualify_name(qualified, sizeof(qualified), class_ns, name_tok->value);

    if (list_count == 1) {
        if (!is_extl)
            raiseError("'impl' members can't be char[] yet, only 'extl' can", "E1118");
        if (ps->extl_active && ps->extl_type != 0 && ps->extl_type != TOKEN_QUOTE)
            raiseError("This type class expects a string literal", "E1129");
        add_sym(qualified, SYM_STRING);

        // A char[] member becomes a real, writable byte array in the output. Its
        // contents are the string the instance was created with; they are filled
        // in by instantiate_type_class() once `text = extl` has been parsed.
        ASTNode* arr = alloc_node();
        arr->type = NODE_DECLARATION;
        qualify_name(arr->data.var_decl.name, sizeof(arr->data.var_decl.name), class_ns, name_tok->value);
        strcpy(arr->data.var_decl.type, "char[]");
        arr->data.var_decl.value = make_literal("");
        return arr;
    }

    if (is_extl && ps->extl_active && ps->extl_type == TOKEN_QUOTE)
        raiseError("This type class expects a number, not a string literal", "E1129");

    ASTNode* decl = alloc_node();
    decl->type = NODE_DECLARATION;
    qualify_name(decl->data.var_decl.name, sizeof(decl->data.var_decl.name), class_ns, name_tok->value);
    strcpy(decl->data.var_decl.type, base);
    decl->data.var_decl.value = make_literal(strcmp(base, "float") == 0 ? "0.0" : "0");
    add_sym(qualified, SYM_READONLY);
    return decl;
}


static ASTNode* parse_use_body(const Token* t, int* c, const char* ns, ARGS_CONTEX* ctx) {
    advance(t, c);
    advance(t, c);

    if (peek(t, c)->type != TOKEN_LPAREN)
        raiseError("Expected '(' after __USE__", "E0009");
    advance(t, c);
    if (peek(t, c)->type != TOKEN_RPAREN)
        raiseError("__USE__ takes no parameters", "E0009");
    advance(t, c);

    ParserState* ps = parser_state();

    ASTNode* body = alloc_node();
    body->type = NODE_PROGRAM;

    ps->in_use_fn = 1;
    body->data.program.statements = parse_block_statements(t, c, ns, &body->data.program.count, "E0010", ctx);
    ps->in_use_fn = 0;

    return body;
}

static ASTNode* parse_class_members(const Token* t, int* c, const char* class_ns, int is_type, ARGS_CONTEX* ctx) {
    ASTNode* program = alloc_node();

    program->type = NODE_PROGRAM;
    program->data.program.count = 0;

    int cap = 8;
    program->data.program.statements = (ASTNode**)malloc(sizeof(ASTNode*) * cap);

    if (!program->data.program.statements)
        raiseError("Memory allocation failed", "E0004");

    int seen_extl = 0;
    int seen_use = 0;

    while (peek(t, c)->type != TOKEN_END && peek(t, c)->type != TOKEN_EOF) {
        ASTNode* member = NULL;

        switch (peek(t, c)->type) {
            case TOKEN_NEWLINE:
                advance(t, c);
                continue;
            case TOKEN_EXTL:
            case TOKEN_IMPL: {
                int is_extl = (peek(t, c)->type == TOKEN_EXTL);
                if (!is_type)
                    raiseError("'extl' and 'impl' members are only allowed in type classes", "E1121");
                if (is_extl && seen_extl)
                    raiseError("A type class can only have one 'extl' member", "E1123");
                if (is_extl)
                    seen_extl = 1;
                member = parse_type_member(t, c, class_ns, is_extl);
                break;
            }
            case TOKEN_FUN: {
                Token* fname = (Token*)&t[*c + 1];
                if (fname->type == TOKEN_NAME && strcmp(fname->value, "__USE__") == 0) {
                    if (!is_type)
                        raiseError("__USE__ is only allowed in type classes", "E1122");
                    if (!seen_extl)
                        raiseError("Declare the 'extl' member (and any 'impl' members) before __USE__", "E1123");
                    if (seen_use)
                        raiseError("A type class can only have one __USE__ function", "E1122");
                    seen_use = 1;
                    member = parse_use_body(t, c, class_ns, ctx);
                } else {
                    member = parse_function(t, c, class_ns, ctx);
                }
                break;
            }
            case TOKEN_VAR_DEF:
            case TOKEN_CONST:
            case TOKEN_INT:
            case TOKEN_FLOAT:
            case TOKEN_CHAR:
                member = parse_statement(t, c, class_ns, ctx);
                break;
            default:
                raiseError("Only variables and functions are allowed inside a class", "E1111");
                advance(t, c);
                continue;
        }

        if (member == NULL)
            continue;

        if (member->type == NODE_PROGRAM) {
            for (int i = 0; i < member->data.program.count; i++)
                class_push(program, &cap, member->data.program.statements[i]);
            free(member->data.program.statements);
            free(member);
            continue;
        }

        class_push(program, &cap, member);

    }

    if (peek(t, c)->type == TOKEN_END) {
        advance(t, c);
    } else {
        raiseError("Unexpected end of file: missing 'end' for class block", "E1111");
    }

    if (is_type && !seen_extl)
        raiseError("A type class needs an 'extl' member", "E1123");

    return program;
}

static ASTNode* parse_class(const Token* t, int* c, const char* ns, ARGS_CONTEX* ctx) {
    advance(t, c);

    Token* name_token = peek(t, c);
    if (name_token->type != TOKEN_NAME)
        raiseError("Expected class name after 'class'", "E1111");
    advance(t, c);

    int is_type = 0;
    if (peek(t, c)->type == TOKEN_COLON) {
        advance(t, c);
        Token* kind = peek(t, c);
        if (kind->type != TOKEN_NAME || strcmp(kind->value, "type") != 0)
            raiseError("Expected 'type' after ':' in class declaration", "E1116");
        advance(t, c);
        is_type = 1;
    }

    ParserState* ps = parser_state();
    if (ps->class_def_count >= PARSER_MAX_CLASSES)
        raiseError("Too many classes", "E1113");

    ClassDef* def = &ps->class_defs[ps->class_def_count];
    qualify_name(def->name, sizeof(def->name), ns, name_token->value);
    def->tokens = t;
    def->body_start = *c;
    def->is_type = is_type;

    int saved_syms = ps->sym_count;
    ps->extl_active = is_type;
    ps->extl_type = (TokenType)0;
    ps->extl_value[0] = '\0';

    // This pass only validates the class body; the result is thrown away, so
    // the whole tree (not just the container) has to be freed.
    ASTNode* validated = parse_class_members(t, c, def->name, is_type, ctx);

    ps->extl_active = 0;
    ps->sym_count = saved_syms;

    free_ast(validated);

    ps->class_def_count++;

    ASTNode* empty = alloc_node();
    empty->type = NODE_PROGRAM;
    empty->data.program.count = 0;
    empty->data.program.statements = (ASTNode**)malloc(sizeof(ASTNode*));
    if (!empty->data.program.statements)
        raiseError("Memory allocation failed", "E0004");
    return empty;
}

static ASTNode* instantiate_class(const ClassDef* def, const char* instance_ns, ARGS_CONTEX* ctx) {
    int idx = def->body_start;
    return parse_class_members(def->tokens, &idx, instance_ns, 0, ctx);
}

static ASTNode* instantiate_type_class(const ClassDef* def, const char* instance_ns, const Token* extl_tok,
                                       ARGS_CONTEX* ctx) {
    ParserState* ps = parser_state();
    int idx = def->body_start;

    ps->extl_active = 1;
    ps->extl_type = extl_tok->type;
    snprintf(ps->extl_value, sizeof(ps->extl_value), "%s", extl_tok->value);

    ASTNode* program = parse_class_members(def->tokens, &idx, instance_ns, 1, ctx);

    ps->extl_active = 0;

    // Every char[] member now has its final text (set by `text = extl` in
    // __USE__): copy it into the array declaration so the backend can emit
    // `@instance.text = global [N x i8] c"..."`.
    for (int i = 0; i < program->data.program.count; i++) {
        ASTNode* m = program->data.program.statements[i];
        if (m->type == NODE_DECLARATION && strcmp(m->data.var_decl.type, "char[]") == 0 && m->data.var_decl.value) {
            TypeSym* sym = find_sym(m->data.var_decl.name);
            if (sym)
                snprintf(m->data.var_decl.value->data.literal.value, sizeof(m->data.var_decl.value->data.literal.value),
                         "%s", sym->value);
        }
    }

    return program;
}

ASTNode* parse(const Token* tokens, int count, ARGS_CONTEX* ctx) {
    (void)count;
    int current_token = 0;

    char ns_stack[10][64];
    int ns_depth = 0;
    // worst case: 10 names of 63 chars, 9 dots, NUL
    char current_namespace[10 * 64] = "";

    ASTNode* program_node = alloc_node();

    program_node->type = NODE_PROGRAM;
    program_node->data.program.count = 0;

    int statement_capacity = 100;
    program_node->data.program.statements = (ASTNode**)malloc(sizeof(ASTNode*) * statement_capacity);
    if (!program_node->data.program.statements)
        raiseError("Memory allocation failed", "E0004");

    while (peek(tokens, &current_token)->type != TOKEN_EOF) {
        Token* current = peek(tokens, &current_token);

        if (current->type == TOKEN_NAMESPACE) {
            advance(tokens, &current_token);

            Token* name_token = peek(tokens, &current_token);
            if (name_token->type != TOKEN_NAME)
                raiseError("Expected identifier after 'namespace'", "E0009");

            if (ns_depth >= 10)
                raiseError("Maximum namespace depth exceeded", "E0008.1");

            strcpy(ns_stack[ns_depth++], name_token->value);
            advance(tokens, &current_token);

            current_namespace[0] = '\0';
            for (int i = 0; i < ns_depth; i++) {
                strcat(current_namespace, ns_stack[i]);
                if (i < ns_depth - 1)
                    strcat(current_namespace, ".");
            }
            continue;
        }

        if (current->type == TOKEN_INLINE) {
            advance(tokens, &current_token); // Consume TOKEN_INLINE

            ASTNode* inlineNode = alloc_node();

            inlineNode->type = NODE_INLINE;
            inlineNode->data.inline_code.code[0] = '\0';

            // 1. Read target platform/language identifier (e.g. inline c, inline cpp)
            Token* target_token = peek(tokens, &current_token);
            if (target_token->type != TOKEN_NAME && target_token->type != TOKEN_QUOTE) {
                free(inlineNode);
                raiseError("Expected target specifier after 'inline'", "E0009");
            }

            snprintf(inlineNode->data.inline_code.target,
                    sizeof(inlineNode->data.inline_code.target),
                    "%s", target_token->value);
            advance(tokens, &current_token); // Consume target specifier token

            // 2. Accumulate tokens into inline code buffer until TOKEN_END or TOKEN_EOF
            size_t buffer_size = sizeof(inlineNode->data.inline_code.code);

            while (peek(tokens, &current_token)->type != TOKEN_END &&
                peek(tokens, &current_token)->type != TOKEN_EOF) {

                Token* tok = peek(tokens, &current_token);
                size_t current_len = strlen(inlineNode->data.inline_code.code);

                if (current_len < buffer_size - 1) {
                    // Append token value
                    snprintf(inlineNode->data.inline_code.code + current_len,
                            buffer_size - current_len,
                            "%s ", tok->value);
                }

                advance(tokens, &current_token); // Move to next token
            }

            // 3. Consume terminating TOKEN_END
            if (peek(tokens, &current_token)->type == TOKEN_END) {
                advance(tokens, &current_token); // Consume TOKEN_END
            } else {
                free(inlineNode);
                raiseError("Unexpected end of file: missing 'end' for inline block", "E0010");
            }

            // 4. Append node to program_node statements array
            if (program_node->data.program.count >= statement_capacity) {
                statement_capacity *= 2;
                ASTNode** temp = (ASTNode**)realloc(program_node->data.program.statements,
                                                    sizeof(ASTNode*) * statement_capacity);
                if (!temp) {
                    free(inlineNode);
                    free(program_node->data.program.statements);
                    free(program_node);
                    raiseError("Memory allocation failed while expanding statements", "E0004");
                }
                program_node->data.program.statements = temp;
            }

            program_node->data.program.statements[program_node->data.program.count++] = inlineNode;
            continue;
        }

        if (current->type == TOKEN_FUN) {
            ASTNode* funNode = parse_function(tokens, &current_token, current_namespace, ctx);

            if (program_node->data.program.count >= statement_capacity) {
                statement_capacity *= 2;
                ASTNode** temp =
                    (ASTNode**)realloc(program_node->data.program.statements, sizeof(ASTNode*) * statement_capacity);
                if (!temp) {
                    free(program_node->data.program.statements);
                    free(program_node);
                    raiseError("Memory allocation failed while expanding statements", "E0004");
                }
                program_node->data.program.statements = temp;
            }
            program_node->data.program.statements[program_node->data.program.count++] = funNode;
            continue;
        }

        if (current->type == TOKEN_END) {
            advance(tokens, &current_token);
            if (ns_depth == 0)
                raiseError("Unexpected 'end' without matching entry", "E0010");

            ns_depth--;

            current_namespace[0] = '\0';
            for (int i = 0; i < ns_depth; i++) {
                strcat(current_namespace, ns_stack[i]);
                if (i < ns_depth - 1)
                    strcat(current_namespace, ".");
            }
            continue;
        }

        ASTNode* stmt = NULL;
        ClassDef* inst_class = NULL;
        ClassDef* type_class = NULL;

        if (current->type == TOKEN_NAME && ((Token*)&tokens[current_token + 1])->type == TOKEN_NAME &&
            ((Token*)&tokens[current_token + 2])->type == TOKEN_ASSIGN) {
            type_class = find_class(current_namespace, current->value);
            if (type_class && !type_class->is_type)
                type_class = NULL;
        }

        if (!type_class && current->type == TOKEN_VAR_DEF &&
            ((Token*)&tokens[current_token + 1])->type == TOKEN_NAME &&
            ((Token*)&tokens[current_token + 2])->type == TOKEN_VAR_INFER &&
            ((Token*)&tokens[current_token + 3])->type == TOKEN_NAME) {
            inst_class = find_class(current_namespace, ((Token*)&tokens[current_token + 3])->value);
        }

        if (type_class) {
            advance(tokens, &current_token);
            Token* inst_name = advance(tokens, &current_token);
            advance(tokens, &current_token);

            Token* lit = peek(tokens, &current_token);
            if (lit->type != TOKEN_QUOTE && lit->type != TOKEN_L_INT && lit->type != TOKEN_L_FLOAT)
                raiseError("A type class value must be initialised with a literal", "E1129");
            advance(tokens, &current_token);

            char instance_ns[10 * 64];
            qualify_name(instance_ns, sizeof(instance_ns), current_namespace, inst_name->value);
            stmt = instantiate_type_class(type_class, instance_ns, lit, ctx);
        } else if (inst_class) {
            if (inst_class->is_type)
                raiseError("A type class is not a constructor; declare a value instead (e.g. `string s = \"hi\"`)",
                           "E1115");

            advance(tokens, &current_token);
            Token* inst_name = advance(tokens, &current_token);
            advance(tokens, &current_token);
            advance(tokens, &current_token);

            if (peek(tokens, &current_token)->type == TOKEN_LPAREN) {
                advance(tokens, &current_token);
                if (peek(tokens, &current_token)->type != TOKEN_RPAREN)
                    raiseError("Class instantiation takes no arguments", "E1114");
                advance(tokens, &current_token);
            }

            char instance_ns[10 * 64];
            qualify_name(instance_ns, sizeof(instance_ns), current_namespace, inst_name->value);
            stmt = instantiate_class(inst_class, instance_ns, ctx);
        } else if (current->type == TOKEN_CLASS) {
            stmt = parse_class(tokens, &current_token, current_namespace, ctx);
        } else {
            stmt = parse_statement(tokens, &current_token, current_namespace, ctx);
        }

        if (stmt != NULL) {
            if (stmt->type == NODE_PROGRAM) {
                for (int imported_index = 0; imported_index < stmt->data.program.count; imported_index++) {
                    if (program_node->data.program.count >= statement_capacity) {
                        statement_capacity *= 2;
                        ASTNode** temp = (ASTNode**)realloc(program_node->data.program.statements,
                                                            sizeof(ASTNode*) * statement_capacity);
                        if (!temp)
                            raiseError("Memory allocation failed while expanding statements", "E0004");
                        program_node->data.program.statements = temp;
                    }
                    program_node->data.program.statements[program_node->data.program.count++] =
                        stmt->data.program.statements[imported_index];
                }
                free(stmt->data.program.statements);
                free(stmt);
                continue;
            }

            if (program_node->data.program.count >= statement_capacity) {
                statement_capacity *= 2;
                ASTNode** temp =
                    (ASTNode**)realloc(program_node->data.program.statements, sizeof(ASTNode*) * statement_capacity);
                if (!temp) {
                    free(program_node->data.program.statements);
                    free(program_node);
                    raiseError("Memory allocation failed while expanding statements", "E0004");
                }
                program_node->data.program.statements = temp;
            }

            int idx = program_node->data.program.count;
            program_node->data.program.statements[idx] = stmt;
            program_node->data.program.count++;
        }
    }

    if (ns_depth > 0) {
        raiseError("Unexpected end of file: missing 'end' for namespace", "E0010");
    }

    return program_node;
}

ASTNode* parse_if(const Token* t, int* c, const char* ns, ARGS_CONTEX* ctx) {
    advance(t, c);
    ASTNode* node = alloc_node();
    node->type = NODE_IF;
    node->data.if_stmt.condition = NULL;

    int cap = 8;
    node->data.if_stmt.then_count = 0;
    node->data.if_stmt.then_statements = (ASTNode**)malloc(sizeof(ASTNode*) * cap);
    if (!node->data.if_stmt.then_statements)
        raiseError("Memory allocation failed", "E0004");
    node->data.if_stmt.else_node = NULL;

    // optional parentheses around condition: allow `if expr` or `if (expr)`
    ASTNode* condition = NULL;
    if (peek(t, c)->type == TOKEN_LPAREN) {
        advance(t, c);
        condition = parse_expression(t, c, ns, ctx);
        if (peek(t, c)->type == TOKEN_RPAREN) {
            advance(t, c);
        } else {
            raiseError("Missing ')' after if condition", "E0020.2");
        }
    } else {
        condition = parse_expression(t, c, ns, ctx);
    }
    node->data.if_stmt.condition = condition;

    skip_optional_colon(t, c);  // `if cond:`

    while (peek(t, c)->type != TOKEN_ELSEIF && peek(t, c)->type != TOKEN_ELSE && peek(t, c)->type != TOKEN_END &&
           peek(t, c)->type != TOKEN_EOF) {
        ASTNode* inner = parse_statement(t, c, ns, ctx);
        if (inner != NULL) {
            if (node->data.if_stmt.then_count >= cap) {
                cap *= 2;
                ASTNode** tmp = (ASTNode**)realloc(node->data.if_stmt.then_statements, sizeof(ASTNode*) * cap);
                if (!tmp) {
                    free(node->data.if_stmt.then_statements);
                    free(node);
                    raiseError("Memory allocation failed while expanding if statements", "E0004");
                }
                node->data.if_stmt.then_statements = tmp;
            }
            node->data.if_stmt.then_statements[node->data.if_stmt.then_count++] = inner;
        }
    }

    ASTNode* current_if = node;
    while (peek(t, c)->type == TOKEN_ELSEIF) {
        advance(t, c);

        ASTNode* elseif_cond = NULL;
        if (peek(t, c)->type == TOKEN_LPAREN) {
            advance(t, c);
            elseif_cond = parse_expression(t, c, ns, ctx);
            if (peek(t, c)->type == TOKEN_RPAREN) {
                advance(t, c);
            } else {
                raiseError("Missing ')' after elseif condition", "E0021.2");
            }
        } else {
            elseif_cond = parse_expression(t, c, ns, ctx);
        }

        skip_optional_colon(t, c);  // `elseif cond:`

        ASTNode* elseif_node = alloc_node();
        elseif_node->type = NODE_IF;
        elseif_node->data.if_stmt.condition = elseif_cond;
        int cap2 = 8;
        elseif_node->data.if_stmt.then_count = 0;
        elseif_node->data.if_stmt.then_statements = (ASTNode**)malloc(sizeof(ASTNode*) * cap2);
        if (!elseif_node->data.if_stmt.then_statements)
            raiseError("Memory allocation failed", "E0004");
        elseif_node->data.if_stmt.else_node = NULL;

        while (peek(t, c)->type != TOKEN_ELSEIF && peek(t, c)->type != TOKEN_ELSE && peek(t, c)->type != TOKEN_END &&
               peek(t, c)->type != TOKEN_EOF) {
            ASTNode* inner = parse_statement(t, c, ns, ctx);
            if (inner != NULL) {
                if (elseif_node->data.if_stmt.then_count >= cap2) {
                    cap2 *= 2;
                    ASTNode** tmp =
                        (ASTNode**)realloc(elseif_node->data.if_stmt.then_statements, sizeof(ASTNode*) * cap2);
                    if (!tmp) {
                        free(elseif_node->data.if_stmt.then_statements);
                        free(elseif_node);
                        raiseError("Memory allocation failed while expanding elseif statements", "E0004");
                    }
                    elseif_node->data.if_stmt.then_statements = tmp;
                }
                elseif_node->data.if_stmt.then_statements[elseif_node->data.if_stmt.then_count++] = inner;
            }
        }

        current_if->data.if_stmt.else_node = elseif_node;
        current_if = elseif_node;
    }

    if (peek(t, c)->type == TOKEN_ELSE) {
        advance(t, c);

        skip_optional_colon(t, c);  // `else:`

        // create a program-like node to hold else statements
        ASTNode* else_block = alloc_node();
        else_block->type = NODE_PROGRAM;
        int cap3 = 8;
        else_block->data.program.count = 0;
        else_block->data.program.statements = (ASTNode**)malloc(sizeof(ASTNode*) * cap3);
        if (!else_block->data.program.statements)
            raiseError("Memory allocation failed", "E0004");

        while (peek(t, c)->type != TOKEN_END && peek(t, c)->type != TOKEN_EOF) {
            ASTNode* inner = parse_statement(t, c, ns, ctx);
            if (inner != NULL) {
                if (else_block->data.program.count >= cap3) {
                    cap3 *= 2;
                    ASTNode** tmp = (ASTNode**)realloc(else_block->data.program.statements, sizeof(ASTNode*) * cap3);
                    if (!tmp) {
                        free(else_block->data.program.statements);
                        free(else_block);
                        raiseError("Memory allocation failed while expanding else statements", "E0004");
                    }
                    else_block->data.program.statements = tmp;
                }
                else_block->data.program.statements[else_block->data.program.count++] = inner;
            }
        }

        if (peek(t, c)->type == TOKEN_END) {
            advance(t, c);
        } else {
            raiseError("Unexpected end of file: missing 'end' for if/else block", "E0022");
        }

        current_if->data.if_stmt.else_node = else_block;
        return node;
    }

    if (peek(t, c)->type == TOKEN_END) {
        advance(t, c);
        return node;
    }

    return node;
}