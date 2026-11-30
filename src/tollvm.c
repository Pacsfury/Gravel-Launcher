#define MAX_EMITTED_GLOBALS 1024
#define MAX_EMITTED_FUNCS 1024

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../include/argc.h"
#include "../include/ast.h"
#include "../include/tokens.h"
#include "../include/tollvm.h"

static const char* llvm_type_for(const char* type_name);
static char* compile_node(FILE* outf, ASTNode* node, int* register_count);
static char* compile_value_node(FILE* outf, ASTNode* node, int* register_count);
static const char* expr_type(ASTNode* node);

static const char* current_function_return_type = "void";
static char emitted_globals[MAX_EMITTED_GLOBALS][256];
static int emitted_globals_count = 0;
static int current_function_has_return = 0;
static int current_function_param_count = 0;
static char current_function_param_names[32][64];
static char* current_function_param_ptrs[32];
static char current_function_param_types[32][32];
static char emitted_funcs[MAX_EMITTED_FUNCS][256];
/* Source-level type of every global: "int", "float", "char*", "int*" or "char[]" */
static char emitted_globals_types[MAX_EMITTED_GLOBALS][32];
static char emitted_funcs_ret[MAX_EMITTED_FUNCS][32];
static int emitted_funcs_count = 0;

/* ---------- type helpers ---------- */

static int is_ptr_type(const char* t) { return t != NULL && strchr(t, '*') != NULL; }

/* 8 byte alignment for pointers, 4 for everything else */
static const char* align_for(const char* llvm_ty) { return strcmp(llvm_ty, "ptr") == 0 ? "8" : "4"; }

/* LLVM type of the element a pointer of this source type points at */
static const char* elem_llvm_for(const char* src) { return strncmp(src, "char", 4) == 0 ? "i8" : "i32"; }

static int elem_size_for(const char* src) { return strncmp(src, "char", 4) == 0 ? 1 : 4; }

static void register_emitted_function(const char* name, const char* ret) {
    if (emitted_funcs_count < MAX_EMITTED_FUNCS) {
        strcpy(emitted_funcs[emitted_funcs_count], name);
        strncpy(emitted_funcs_ret[emitted_funcs_count], ret, sizeof(emitted_funcs_ret[0]) - 1);
        emitted_funcs_ret[emitted_funcs_count][sizeof(emitted_funcs_ret[0]) - 1] = '\0';
        emitted_funcs_count++;
    }
}

static const char* lookup_emitted_function_return(const char* name) {
    for (int i = 0; i < emitted_funcs_count; i++) {
        if (strcmp(emitted_funcs[i], name) == 0)
            return emitted_funcs_ret[i];
    }
    return NULL;
}

static int already_emitted(const char* name) {
    for (int i = 0; i < emitted_globals_count; i++) {
        if (strcmp(emitted_globals[i], name) == 0) {
            return 1;
        }
    }
    return 0;
}

static void mark_emitted(const char* name, const char* src_type) {
    if (emitted_globals_count < MAX_EMITTED_GLOBALS) {
        strcpy(emitted_globals[emitted_globals_count], name);
        strncpy(emitted_globals_types[emitted_globals_count], src_type, sizeof(emitted_globals_types[0]) - 1);
        emitted_globals_types[emitted_globals_count][sizeof(emitted_globals_types[0]) - 1] = '\0';
        emitted_globals_count++;
    }
}

static const char* lookup_global_src(const char* name) {
    for (int i = 0; i < emitted_globals_count; i++) {
        if (strcmp(emitted_globals[i], name) == 0) {
            return emitted_globals_types[i];
        }
    }
    return "int";  // Fallback
}

static const char* lookup_global_type(const char* name) { return llvm_type_for(lookup_global_src(name)); }

static const char* llvm_type_for(const char* type_name) {
    if (!type_name || type_name[0] == '\0')
        return "i32";
    if (strchr(type_name, '*'))
        return "ptr";
    if (strcmp(type_name, "int") == 0)
        return "i32";
    if (strcmp(type_name, "float") == 0)
        return "float";
    if (strcmp(type_name, "void") == 0)
        return "void";
    return "i32";
}

static int find_param(const char* name) {
    for (int i = 0; i < current_function_param_count; i++) {
        if (strcmp(name, current_function_param_names[i]) == 0)
            return i;
    }
    return -1;
}

/* Source type of the thing an index expression is applied to */
static const char* index_base_src(const char* name) {
    int pi = find_param(name);
    if (pi >= 0)
        return current_function_param_types[pi];
    return lookup_global_src(name);
}

/* Type of `base[i]`'s address: a char[] decays to char*, pointers keep their type */
static const char* index_ptr_type(const char* base_src) {
    if (strcmp(base_src, "char[]") == 0)
        return "char*";
    return base_src;
}

/*
 * Static type of an expression, decided from the AST only (no code is emitted).
 * Returns "int", "char*" or "int*".
 */
static const char* expr_type(ASTNode* node) {
    if (!node)
        return "int";

    switch (node->type) {
        case NODE_VARIABLE: {
            int pi = find_param(node->data.literal.value);
            const char* src = (pi >= 0) ? current_function_param_types[pi] : lookup_global_src(node->data.literal.value);
            return is_ptr_type(src) ? src : "int";
        }
        case NODE_UNARY_OP: {
            if (node->data.unary_op.op == TOKEN_AMPERSAND) {
                ASTNode* operand = node->data.unary_op.operand;
                if (operand->type == NODE_INDEX) {
                    const char* base = index_base_src(operand->data.reassign.name);
                    if (strcmp(base, "char[]") == 0 || is_ptr_type(base))
                        return index_ptr_type(base);
                    return "int";
                }
                return "int*";
            }
            return "int";
        }
        case NODE_BINARY_OP: {
            TokenType op = node->data.binary_op.op;
            if (op == TOKEN_ADD || op == TOKEN_SUB) {
                const char* lt = expr_type(node->data.binary_op.left);
                const char* rt = expr_type(node->data.binary_op.right);
                if (is_ptr_type(lt) && is_ptr_type(rt))
                    return "int";  // pointer difference
                if (is_ptr_type(lt))
                    return lt;
                if (is_ptr_type(rt) && op == TOKEN_ADD)
                    return rt;
            }
            return "int";
        }
        case NODE_CALL: {
            const char* rt = lookup_emitted_function_return(node->data.fun_call.name);
            if (rt && strcmp(rt, "ptr") == 0)
                return "char*";
            return "int";
        }
        default:
            return "int";
    }
}

/* Writes `s` as the body of an LLVM c"..." constant */
static void emit_llvm_cstring(FILE* outf, const char* s) {
    for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
        if (*p >= 32 && *p < 127 && *p != '"' && *p != '\\')
            fputc(*p, outf);
        else
            fprintf(outf, "\\%02X", *p);
    }
}

static void emit_globals_for_statement(ASTNode* stmt, FILE* outf) {
    if (!stmt)
        return;

    if (stmt->type == NODE_DECLARATION || stmt->type == NODE_CONSTANT) {
        if (!already_emitted(stmt->data.var_decl.name)) {
            /* char[] member of a type class: a real, writable byte array */
            if (strcmp(stmt->data.var_decl.type, "char[]") == 0) {
                const char* s = stmt->data.var_decl.value ? stmt->data.var_decl.value->data.literal.value : "";
                fprintf(outf, "@%s = global [%zu x i8] c\"", stmt->data.var_decl.name, strlen(s) + 1);
                emit_llvm_cstring(outf, s);
                fprintf(outf, "\\00\", align 1\n");
                mark_emitted(stmt->data.var_decl.name, "char[]");
                return;
            }

            const char* type_str = llvm_type_for(stmt->data.var_decl.type);
            const char* init = "0";
            if (strcmp(type_str, "float") == 0)
                init = "0.0";
            else if (strcmp(type_str, "ptr") == 0)
                init = "null";
            fprintf(outf, "@%s = global %s %s, align %s\n", stmt->data.var_decl.name, type_str, init,
                    align_for(type_str));
            mark_emitted(stmt->data.var_decl.name, stmt->data.var_decl.type);
        }
        return;
    }

    if (stmt->type == NODE_REASSIGN) {
        if (!already_emitted(stmt->data.var_decl.name)) {
            raiseError("An undeclared variable cannot be reassigned", "E0030");
        }
        return;
    }

    if (stmt->type == NODE_FUN_DEF && stmt->data.fun_def.body && stmt->data.fun_def.body->type == NODE_PROGRAM) {
        for (int i = 0; i < stmt->data.fun_def.body->data.program.count; i++) {
            emit_globals_for_statement(stmt->data.fun_def.body->data.program.statements[i], outf);
        }
        return;
    }

    if (stmt->type == NODE_REPEAT) {
        for (int i = 0; i < stmt->data.repeat_stmt.count; i++) {
            emit_globals_for_statement(stmt->data.repeat_stmt.statements[i], outf);
        }
        return;
    }

    if (stmt->type == NODE_WHILE) {
        for (int i = 0; i < stmt->data.while_stmt.count; i++) {
            emit_globals_for_statement(stmt->data.while_stmt.statements[i], outf);
        }
        return;
    }

    if (stmt->type == NODE_FOR) {
        emit_globals_for_statement(stmt->data.for_stmt.init, outf);
        for (int i = 0; i < stmt->data.for_stmt.count; i++) {
            emit_globals_for_statement(stmt->data.for_stmt.statements[i], outf);
        }
        emit_globals_for_statement(stmt->data.for_stmt.increment, outf);
        return;
    }

    if (stmt->type == NODE_IF) {
        for (int i = 0; i < stmt->data.if_stmt.then_count; i++) {
            emit_globals_for_statement(stmt->data.if_stmt.then_statements[i], outf);
        }
        if (stmt->data.if_stmt.else_node) {
            if (stmt->data.if_stmt.else_node->type == NODE_IF) {
                emit_globals_for_statement(stmt->data.if_stmt.else_node, outf);
            } else if (stmt->data.if_stmt.else_node->type == NODE_PROGRAM) {
                for (int j = 0; j < stmt->data.if_stmt.else_node->data.program.count; j++) {
                    emit_globals_for_statement(stmt->data.if_stmt.else_node->data.program.statements[j], outf);
                }
            }
        }
    }
}

static void clear_current_function_param_ptrs(void) {
    for (int i = 0; i < current_function_param_count; i++) {
        free(current_function_param_ptrs[i]);
        current_function_param_ptrs[i] = NULL;
    }
}

static void emit_function_definition(FILE* outf, ASTNode* node) {
    if (!node || node->type != NODE_FUN_DEF)
        return;

    clear_current_function_param_ptrs();
    current_function_param_count = 0;

    const char* return_type = llvm_type_for(node->data.fun_def.returnType);
    register_emitted_function(node->data.fun_def.name, return_type);
    char arguments[256] = "";

    if (node->data.fun_def.arguments) {
        int max_params = sizeof(current_function_param_names) / sizeof(current_function_param_names[0]);

        for (int i = 0; i < 32; i++) {
            fun_args* arg = &node->data.fun_def.arguments[i];
            if (arg->name[0] == '\0')
                break;

            if (current_function_param_count >= max_params) {
                break;
            }

            const char* arg_type = llvm_type_for(arg->type);

            size_t current_len = strlen(arguments);
            if (current_len < sizeof(arguments)) {
                snprintf(arguments + current_len, sizeof(arguments) - current_len, "%s%s %%%s",
                         (arguments[0] != '\0') ? ", " : "", arg_type, arg->name);
            }

            strncpy(current_function_param_names[current_function_param_count], arg->name,
                    sizeof(current_function_param_names[0]) - 1);
            current_function_param_names[current_function_param_count][sizeof(current_function_param_names[0]) - 1] =
                '\0';

            strncpy(current_function_param_types[current_function_param_count], arg->type,
                    sizeof(current_function_param_types[0]) - 1);
            current_function_param_types[current_function_param_count][sizeof(current_function_param_types[0]) - 1] =
                '\0';

            size_t name_len = strlen(arg->name);
            size_t ptr_name_len = name_len + strlen(".addr") + 1;
            current_function_param_ptrs[current_function_param_count] = malloc(ptr_name_len);
            if (!current_function_param_ptrs[current_function_param_count]) {
                fprintf(stderr, "Memory allocation failed in LLVM generator\n");
                exit(EXIT_FAILURE);
            }
            snprintf(current_function_param_ptrs[current_function_param_count], ptr_name_len, "%s.addr", arg->name);

            current_function_param_count++;
        }
    }
    fprintf(outf, "define %s @%s(%s) {\n", return_type, node->data.fun_def.name, arguments);
    fprintf(outf, "entry:\n");

    for (int i = 0; i < current_function_param_count; i++) {
        const char* arg_type = llvm_type_for(current_function_param_types[i]);
        fprintf(outf, "    %%%s = alloca %s, align %s\n", current_function_param_ptrs[i], arg_type,
                align_for(arg_type));
        fprintf(outf, "    store %s %%%s, ptr %%%s, align %s\n", arg_type, current_function_param_names[i],
                current_function_param_ptrs[i], align_for(arg_type));
    }

    int function_register_count = 1;
    /* set current function return type for use by compile_node when emitting returns */
    current_function_return_type = return_type;
    current_function_has_return = 0;
    if (node->data.fun_def.body && node->data.fun_def.body->type == NODE_PROGRAM) {
        for (int i = 0; i < node->data.fun_def.body->data.program.count; i++) {
            ASTNode* stmt = node->data.fun_def.body->data.program.statements[i];
            char* leftover = compile_node(outf, stmt, &function_register_count);
            if (leftover)
                free(leftover);
        }
    }

    /* reset current function return type after body compiled */
    const int had_ret = current_function_has_return;
    current_function_return_type = "void";
    current_function_has_return = 0;

    if (!had_ret) {
        if (strcmp(return_type, "void") == 0) {
            fprintf(outf, "    ret void\n");
        } else if (strcmp(return_type, "float") == 0) {
            fprintf(outf, "    ret float 0.0\n");
        } else if (strcmp(return_type, "ptr") == 0) {
            fprintf(outf, "    ret ptr null\n");
        } else {
            fprintf(outf, "    ret %s 0\n", return_type);
        }
    }

    fprintf(outf, "}\n\n");

    /* the parameters belong to the function that was just emitted */
    clear_current_function_param_ptrs();
    current_function_param_count = 0;
}

// compile_node returns NULL for statements; require a value when the node is
// used in a value position (operand, argument, condition, ...).
static char* compile_value_node(FILE* outf, ASTNode* node, int* register_count) {
    char* val = compile_node(outf, node, register_count);
    if (!val) {
        raiseError("Expression does not produce a value", "E0032");
    }
    return val;
}

static char* safe_strdup(const char* s) {
    char* d = malloc(strlen(s) + 1);
    if (d == NULL) {
        fprintf(stderr, "Memory allocation failed in LLVM generator\n");
        exit(EXIT_FAILURE);
    }
    strcpy(d, s);
    return d;
}

static char* reg_name(int reg) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%%%d", reg);
    return safe_strdup(buf);
}

static int label_counter = 0;
static int loop_label_counter = 0;

void llvm_scho(FILE* outf, const char* val_to_print) { fprintf(outf, "    call void @cprint(i32 %s)\n", val_to_print); }

/*
 * Address of `base[index]`. `base` is a char[] member, or a pointer
 * variable / parameter. Returns the register holding the address.
 */
static char* compile_index_address(FILE* outf, ASTNode* node, int* register_count) {
    const char* name = node->data.reassign.name;
    const char* src = index_base_src(name);

    char* idx = compile_value_node(outf, node->data.reassign.value, register_count);

    char base[300];
    if (strcmp(src, "char[]") == 0) {
        snprintf(base, sizeof(base), "@%s", name);
    } else if (is_ptr_type(src)) {
        int pi = find_param(name);
        int reg = (*register_count)++;
        if (pi >= 0)
            fprintf(outf, "    %%%d = load ptr, ptr %%%s, align 8\n", reg, current_function_param_ptrs[pi]);
        else
            fprintf(outf, "    %%%d = load ptr, ptr @%s, align 8\n", reg, name);
        snprintf(base, sizeof(base), "%%%d", reg);
    } else {
        raiseError("Only char[] members and pointers can be indexed", "E1131");
    }

    int reg = (*register_count)++;
    fprintf(outf, "    %%%d = getelementptr %s, ptr %s, i32 %s\n", reg, elem_llvm_for(index_ptr_type(src)), base, idx);
    free(idx);
    return reg_name(reg);
}

/* Loads an i8/i32 through `ptr_val` and widens it to i32 */
static char* emit_load_through(FILE* outf, const char* ptr_val, const char* ptr_src_type, int* register_count) {
    if (strcmp(elem_llvm_for(ptr_src_type), "i8") == 0) {
        int r1 = (*register_count)++;
        fprintf(outf, "    %%%d = load i8, ptr %s, align 1\n", r1, ptr_val);
        int r2 = (*register_count)++;
        fprintf(outf, "    %%%d = zext i8 %%%d to i32\n", r2, r1);
        return reg_name(r2);
    }
    int r = (*register_count)++;
    fprintf(outf, "    %%%d = load i32, ptr %s, align 4\n", r, ptr_val);
    return reg_name(r);
}

/* pointer +/- integer, integer + pointer, pointer - pointer */
static char* compile_pointer_arith(FILE* outf, ASTNode* node, int* register_count) {
    TokenType op = node->data.binary_op.op;
    ASTNode* ln = node->data.binary_op.left;
    ASTNode* rn = node->data.binary_op.right;
    const char* lt = expr_type(ln);
    const char* rt = expr_type(rn);
    int lp = is_ptr_type(lt);
    int rp = is_ptr_type(rt);

    if (lp && rp) {
        if (op != TOKEN_SUB)
            raiseError("Two pointers cannot be added together", "E1133");
        char* a = compile_value_node(outf, ln, register_count);
        char* b = compile_value_node(outf, rn, register_count);
        int ra = (*register_count)++;
        fprintf(outf, "    %%%d = ptrtoint ptr %s to i64\n", ra, a);
        int rb = (*register_count)++;
        fprintf(outf, "    %%%d = ptrtoint ptr %s to i64\n", rb, b);
        int rd = (*register_count)++;
        fprintf(outf, "    %%%d = sub i64 %%%d, %%%d\n", rd, ra, rb);
        int rtn = (*register_count)++;
        fprintf(outf, "    %%%d = trunc i64 %%%d to i32\n", rtn, rd);
        free(a);
        free(b);
        if (elem_size_for(lt) == 4) {
            int rdv = (*register_count)++;
            fprintf(outf, "    %%%d = sdiv i32 %%%d, 4\n", rdv, rtn);
            return reg_name(rdv);
        }
        return reg_name(rtn);
    }

    if (rp && op == TOKEN_SUB)
        raiseError("A pointer cannot be subtracted from an integer", "E1133");

    const char* ptype = lp ? lt : rt;
    char* p;
    char* n;
    if (lp) {
        p = compile_value_node(outf, ln, register_count);
        n = compile_value_node(outf, rn, register_count);
    } else {
        n = compile_value_node(outf, ln, register_count);
        p = compile_value_node(outf, rn, register_count);
    }

    if (op == TOKEN_SUB) {
        int neg = (*register_count)++;
        fprintf(outf, "    %%%d = sub i32 0, %s\n", neg, n);
        free(n);
        n = reg_name(neg);
    }

    int reg = (*register_count)++;
    fprintf(outf, "    %%%d = getelementptr %s, ptr %s, i32 %s\n", reg, elem_llvm_for(ptype), p, n);
    free(p);
    free(n);
    return reg_name(reg);
}

static char* compile_node(FILE* outf, ASTNode* node, int* register_count) {
    if (!node)
        return NULL;

    switch (node->type) {
        case NODE_LITERAL: {
            const char* v = node->data.literal.value;

            /* escape sequences such as '\n' and '\0' */
            if (v[0] == '\\' && v[1] != '\0' && v[2] == '\0') {
                int code = -1;
                switch (v[1]) {
                    case 'n': code = 10; break;
                    case 't': code = 9; break;
                    case 'r': code = 13; break;
                    case '0': code = 0; break;
                    case '\\': code = 92; break;
                    case '\'': code = 39; break;
                    case '"': code = 34; break;
                    default: break;
                }
                if (code >= 0) {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "%d", code);
                    return safe_strdup(buf);
                }
            }

            if (strlen(v) == 1 && !isdigit((unsigned char)v[0])) {
                char buf[8];
                snprintf(buf, sizeof(buf), "%d", (int)(unsigned char)v[0]);
                return safe_strdup(buf);
            }

            // If the literal is a float (contains a decimal), convert to LLVM's exact hex format
            if (strchr(v, '.') && (isdigit((unsigned char)v[0]) || v[0] == '-')) {
                float f = (float)atof(v);
                double d = (double)f;
                unsigned long long hex = 0;

                // Copy the exact bits of the double into an integer
                memcpy(&hex, &d, sizeof(double));

                char buf[32];
                snprintf(buf, sizeof(buf), "0x%llX", hex);
                return safe_strdup(buf);
            }

            return safe_strdup(v);
        }

        case NODE_REASSIGN: {
            char* val = compile_value_node(outf, node->data.reassign.value, register_count);
            int arg_index = find_param(node->data.reassign.name);
            if (arg_index >= 0) {
                const char* arg_type = llvm_type_for(current_function_param_types[arg_index]);
                fprintf(outf, "    store %s %s, ptr %%%s, align %s\n", arg_type, val,
                        current_function_param_ptrs[arg_index], align_for(arg_type));
            } else if (strcmp(lookup_global_type(node->data.reassign.name), "ptr") == 0) {
                fprintf(outf, "    store ptr %s, ptr @%s, align 8\n", val, node->data.reassign.name);
            } else {
                fprintf(outf, "    store i32 %s, ptr @%s, align 4\n", val, node->data.reassign.name);
            }
            free(val);
            return NULL;
        }

        case NODE_VARIABLE: {
            int pi = find_param(node->data.literal.value);
            if (pi >= 0) {
                const char* arg_type = llvm_type_for(current_function_param_types[pi]);
                int reg = (*register_count)++;
                fprintf(outf, "    %%%d = load %s, ptr %%%s, align %s\n", reg, arg_type,
                        current_function_param_ptrs[pi], align_for(arg_type));
                return reg_name(reg);
            }

            const char* gt = lookup_global_type(node->data.literal.value);
            int reg = (*register_count)++;
            fprintf(outf, "    %%%d = load %s, ptr @%s, align %s\n", reg, gt, node->data.literal.value, align_for(gt));
            return reg_name(reg);
        }

        case NODE_CONSTANT:
        case NODE_DECLARATION: {
            /* char[] members are fully described by their global definition */
            if (strcmp(node->data.var_decl.type, "char[]") == 0)
                return NULL;

            if (node->data.var_decl.value) {
                const char* ty = llvm_type_for(node->data.var_decl.type);
                char* val = compile_value_node(outf, node->data.var_decl.value, register_count);
                fprintf(outf, "    store %s %s, ptr @%s, align %s\n", ty, val, node->data.var_decl.name,
                        align_for(ty));
                free(val);
            }
            return NULL;
        }

        case NODE_INDEX: {
            /* value of `base[i]` */
            const char* ptr_ty = index_ptr_type(index_base_src(node->data.reassign.name));
            char* addr = compile_index_address(outf, node, register_count);
            char* res = emit_load_through(outf, addr, ptr_ty, register_count);
            free(addr);
            return res;
        }

        case NODE_DEREF_ASSIGN: {
            /* `*p = v` and `text[i] = v` */
            ASTNode* pn = node->data.binary_op.left;
            const char* pt = expr_type(pn);
            if (!is_ptr_type(pt))
                raiseError("The target of a '*' assignment must be a pointer", "E1132");

            char* p = compile_value_node(outf, pn, register_count);
            char* v = compile_value_node(outf, node->data.binary_op.right, register_count);

            if (strcmp(elem_llvm_for(pt), "i8") == 0) {
                int t = (*register_count)++;
                fprintf(outf, "    %%%d = trunc i32 %s to i8\n", t, v);
                fprintf(outf, "    store i8 %%%d, ptr %s, align 1\n", t, p);
            } else {
                fprintf(outf, "    store i32 %s, ptr %s, align 4\n", v, p);
            }
            free(p);
            free(v);
            return NULL;
        }

        case NODE_BINARY_OP: {
            TokenType bop = node->data.binary_op.op;

            if ((bop == TOKEN_ADD || bop == TOKEN_SUB) &&
                (is_ptr_type(expr_type(node->data.binary_op.left)) ||
                 is_ptr_type(expr_type(node->data.binary_op.right)))) {
                return compile_pointer_arith(outf, node, register_count);
            }

            int ptr_cmp = is_ptr_type(expr_type(node->data.binary_op.left)) ||
                          is_ptr_type(expr_type(node->data.binary_op.right));

            char* left = compile_value_node(outf, node->data.binary_op.left, register_count);
            char* right = compile_value_node(outf, node->data.binary_op.right, register_count);

            const char* op_str = "";
            switch (bop) {
                case TOKEN_ADD:
                    op_str = "add";
                    break;
                case TOKEN_SUB:
                    op_str = "sub";
                    break;
                case TOKEN_STAR:
                    op_str = "mul";
                    break;
                case TOKEN_DIV:
                    op_str = "sdiv";
                    break;
                case TOKEN_MODULO:
                    op_str = "srem";
                    break;
                case TOKEN_EQUAL:
                    op_str = "eq";
                    break;
                case TOKEN_NE:
                    op_str = "ne";
                    break;
                case TOKEN_LT:
                    op_str = "slt";
                    break;
                case TOKEN_GT:
                    op_str = "sgt";
                    break;
                case TOKEN_LE:
                    op_str = "sle";
                    break;
                case TOKEN_GE:
                    op_str = "sge";
                    break;
                case TOKEN_AMPERSAND:
                    op_str = "and";
                    break;
                case TOKEN_PIPE:
                    op_str = "or";
                    break;
                case TOKEN_CARET:
                    op_str = "xor";
                    break;
                default:
                    op_str = "add";
                    break;
            }
            if (bop == TOKEN_EQUAL || bop == TOKEN_NE || bop == TOKEN_LT || bop == TOKEN_GT || bop == TOKEN_LE ||
                bop == TOKEN_GE) {
                const char* cmp_ty = "i32";
                char pred[8];
                snprintf(pred, sizeof(pred), "%s", op_str);
                const char* ls = left;
                const char* rs = right;

                if (ptr_cmp) {
                    cmp_ty = "ptr";
                    if (pred[0] == 's')
                        pred[0] = 'u';  // pointers compare unsigned
                    if (strcmp(left, "0") == 0)
                        ls = "null";
                    if (strcmp(right, "0") == 0)
                        rs = "null";
                }

                int cmp_reg = (*register_count)++;
                fprintf(outf, "    %%%d = icmp %s %s %s, %s\n", cmp_reg, pred, cmp_ty, ls, rs);
                int zext_reg = (*register_count)++;
                fprintf(outf, "    %%%d = zext i1 %%%d to i32\n", zext_reg, cmp_reg);

                free(left);
                free(right);

                return reg_name(zext_reg);
            } else {
                int reg = (*register_count)++;
                fprintf(outf, "    %%%d = %s i32 %s, %s\n", reg, op_str, left, right);

                free(left);
                free(right);

                return reg_name(reg);
            }
        }

        case NODE_UNARY_OP: {
            TokenType uop = node->data.unary_op.op;
            ASTNode* operand_node = node->data.unary_op.operand;

            /* &x, &text[i] */
            if (uop == TOKEN_AMPERSAND) {
                if (operand_node->type == NODE_INDEX)
                    return compile_index_address(outf, operand_node, register_count);

                if (operand_node->type == NODE_VARIABLE) {
                    int pi = find_param(operand_node->data.literal.value);
                    char buf[300];
                    if (pi >= 0)
                        snprintf(buf, sizeof(buf), "%%%s", current_function_param_ptrs[pi]);
                    else
                        snprintf(buf, sizeof(buf), "@%s", operand_node->data.literal.value);
                    return safe_strdup(buf);
                }
                raiseError("Can only take the address of a variable or an element", "E1134");
                return NULL;
            }

            /* *p */
            if (uop == TOKEN_STAR) {
                const char* pt = expr_type(operand_node);
                if (!is_ptr_type(pt))
                    raiseError("Cannot dereference a value that is not a pointer", "E1132");
                char* p = compile_value_node(outf, operand_node, register_count);
                char* res = emit_load_through(outf, p, pt, register_count);
                free(p);
                return res;
            }

            char* operand = compile_value_node(outf, operand_node, register_count);

            switch (uop) {
                case TOKEN_TILDE: {
                    int reg = (*register_count)++;
                    fprintf(outf, "    %%%d = xor i32 %s, -1\n", reg, operand);
                    free(operand);
                    return reg_name(reg);
                }
                case TOKEN_SUB: {
                    int reg = (*register_count)++;
                    fprintf(outf, "    %%%d = sub i32 0, %s\n", reg, operand);
                    free(operand);
                    return reg_name(reg);
                }
                case TOKEN_ADD:
                    return operand;
                default:
                    raiseError("Unsupported unary operator", "E0033");
                    free(operand);
                    return NULL;
            }
        }

        case NODE_SCHO: {
            char* val = compile_value_node(outf, node->data.scho_stmt.value, register_count);
            llvm_scho(outf, val);
            free(val);
            return NULL;
        }

        case NODE_CALL: {
            const char* rt = NULL;
            if (node->data.fun_call.returnType[0])
                rt = node->data.fun_call.returnType;
            if (!rt)
                rt = lookup_emitted_function_return(node->data.fun_call.name);
            if (!rt)
                rt = "void";

            char args_buf[512] = "";
            if (node->data.fun_call.arguments && node->data.fun_call.arg_count > 0) {
                for (int i = 0; i < node->data.fun_call.arg_count; i++) {
                    ASTNode* arg = node->data.fun_call.arguments[i];
                    const char* arg_ty = is_ptr_type(expr_type(arg)) ? "ptr " : "i32 ";
                    char* arg_val = compile_value_node(outf, arg, register_count);
                    if (i > 0) {
                        strncat(args_buf, ", ", sizeof(args_buf) - strlen(args_buf) - 1);
                    }
                    strncat(args_buf, arg_ty, sizeof(args_buf) - strlen(args_buf) - 1);
                    strncat(args_buf, arg_val, sizeof(args_buf) - strlen(args_buf) - 1);
                    free(arg_val);
                }
            }

            if (strcmp(rt, "void") == 0) {
                if (args_buf[0] != '\0') {
                    fprintf(outf, "    call void @%s(%s)\n", node->data.fun_call.name, args_buf);
                } else {
                    fprintf(outf, "    call void @%s()\n", node->data.fun_call.name);
                }
                return NULL;
            }

            int reg = (*register_count)++;
            if (args_buf[0] != '\0') {
                fprintf(outf, "    %%%d = call %s @%s(%s)\n", reg, rt, node->data.fun_call.name, args_buf);
            } else {
                fprintf(outf, "    %%%d = call %s @%s()\n", reg, rt, node->data.fun_call.name);
            }
            return reg_name(reg);
        }

        case NODE_RETURN: {
            current_function_has_return = 1;
            if (node->data.return_stmt.value) {
                char* val = compile_value_node(outf, node->data.return_stmt.value, register_count);
                if (strcmp(current_function_return_type, "void") == 0) {
                    /* function declared void but return has value: still emit ret i32 by default */
                    fprintf(outf, "    ret i32 %s\n", val);
                } else if (strcmp(current_function_return_type, "float") == 0) {
                    int float_reg = (*register_count)++;
                    fprintf(outf, "    %%%d = sitofp i32 %s to float\n", float_reg, val);
                    fprintf(outf, "    ret float %%%d\n", float_reg);
                } else {
                    fprintf(outf, "    ret %s %s\n", current_function_return_type, val);
                }
                free(val);
            } else {
                fprintf(outf, "    ret void\n");
            }
            return NULL;
        }

        case NODE_IF: {
            int my_id = label_counter++;

            char* cond = compile_value_node(outf, node->data.if_stmt.condition, register_count);
            int cmp_reg = (*register_count)++;
            fprintf(outf, "    %%%d = icmp ne i32 %s, 0\n", cmp_reg, cond);
            free(cond);

            int then_label = my_id * 3 + 1;
            int else_label = my_id * 3 + 2;
            int end_label = my_id * 3 + 3;

            fprintf(outf, "    br i1 %%%d, label %%then%d, label %%else%d\n", cmp_reg, then_label, else_label);

            fprintf(outf, "then%d:\n", then_label);
            int then_returned = 0;
            for (int i = 0; i < node->data.if_stmt.then_count; i++) {
                if (node->data.if_stmt.then_statements[i]->type == NODE_RETURN)
                    then_returned = 1;

                char* leftover = compile_node(outf, node->data.if_stmt.then_statements[i], register_count);
                if (leftover)
                    free(leftover);
            }
            if (!then_returned) {
                fprintf(outf, "    br label %%end%d\n", end_label);
            }

            fprintf(outf, "else%d:\n", else_label);
            int else_returned = 0;
            if (node->data.if_stmt.else_node) {
                if (node->data.if_stmt.else_node->type == NODE_IF) {
                    char* leftover = compile_node(outf, node->data.if_stmt.else_node, register_count);
                    if (leftover)
                        free(leftover);
                } else if (node->data.if_stmt.else_node->type == NODE_PROGRAM) {
                    for (int i = 0; i < node->data.if_stmt.else_node->data.program.count; i++) {
                        if (node->data.if_stmt.else_node->data.program.statements[i]->type == NODE_RETURN)
                            else_returned = 1;

                        char* leftover = compile_node(outf, node->data.if_stmt.else_node->data.program.statements[i],
                                                      register_count);
                        if (leftover)
                            free(leftover);
                    }
                }
            }
            if (!else_returned) {
                fprintf(outf, "    br label %%end%d\n", end_label);
            }

            // end
            fprintf(outf, "end%d:\n", end_label);
            return NULL;
        }

        case NODE_FUN_DEF:
            return NULL;

        case NODE_WHILE: {
            int my_id = loop_label_counter++;

            fprintf(outf, "    br label %%loopcond%d\n", my_id);
            fprintf(outf, "loopcond%d:\n", my_id);

            char* cond = compile_value_node(outf, node->data.while_stmt.condition, register_count);
            int cmp_reg = (*register_count)++;
            fprintf(outf, "    %%%d = icmp ne i32 %s, 0\n", cmp_reg, cond);
            free(cond);
            fprintf(outf, "    br i1 %%%d, label %%loopbody%d, label %%loopend%d\n", cmp_reg, my_id, my_id);

            fprintf(outf, "loopbody%d:\n", my_id);
            int body_returned = 0;
            for (int i = 0; i < node->data.while_stmt.count; i++) {
                if (node->data.while_stmt.statements[i]->type == NODE_RETURN)
                    body_returned = 1;
                char* leftover = compile_node(outf, node->data.while_stmt.statements[i], register_count);
                if (leftover)
                    free(leftover);
                if (body_returned)
                    break;
            }
            if (!body_returned) {
                fprintf(outf, "    br label %%loopcond%d\n", my_id);
            }

            fprintf(outf, "loopend%d:\n", my_id);
            return NULL;
        }

        case NODE_FOR: {
            int my_id = loop_label_counter++;

            if (node->data.for_stmt.init) {
                char* leftover = compile_node(outf, node->data.for_stmt.init, register_count);
                if (leftover)
                    free(leftover);
            }

            fprintf(outf, "    br label %%loopcond%d\n", my_id);
            fprintf(outf, "loopcond%d:\n", my_id);

            // Handle missing condition (infinite loop)
            if (node->data.for_stmt.condition) {
                char* cond = compile_value_node(outf, node->data.for_stmt.condition, register_count);
                int cmp_reg = (*register_count)++;
                fprintf(outf, "    %%%d = icmp ne i32 %s, 0\n", cmp_reg, cond);
                free(cond);
                fprintf(outf, "    br i1 %%%d, label %%loopbody%d, label %%loopend%d\n", cmp_reg, my_id, my_id);
            } else {
                fprintf(outf, "    br label %%loopbody%d\n", my_id);
            }

            fprintf(outf, "loopbody%d:\n", my_id);
            int body_returned = 0;
            for (int i = 0; i < node->data.for_stmt.count; i++) {
                if (node->data.for_stmt.statements[i]->type == NODE_RETURN)
                    body_returned = 1;
                char* leftover = compile_node(outf, node->data.for_stmt.statements[i], register_count);
                if (leftover)
                    free(leftover);
                if (body_returned)
                    break;
            }
            if (!body_returned) {
                if (node->data.for_stmt.increment) {
                    char* leftover = compile_node(outf, node->data.for_stmt.increment, register_count);
                    if (leftover)
                        free(leftover);
                }
                fprintf(outf, "    br label %%loopcond%d\n", my_id);
            }

            fprintf(outf, "loopend%d:\n", my_id);
            return NULL;
        }

        case NODE_PROGRAM:
            return NULL;

        case NODE_REPEAT: {
            for (int r = 0; r < node->data.repeat_stmt.repeat_count; r++) {
                for (int s = 0; s < node->data.repeat_stmt.count; s++) {
                    char* leftover = compile_node(outf, node->data.repeat_stmt.statements[s], register_count);
                    if (leftover)
                        free(leftover);
                }
            }
            return NULL;
        }

        case NODE_INLINE: {
            if (strcmp(node->data.inline_code.target, "llvm") == 0) {
                fputs(node->data.inline_code.code, outf);
                fputc('\n', outf);
            }
            return NULL;
        }

        case NODE_CLASS: {
            fputs(node->data.class_code.code, outf);
            fputc('\n', outf);
            return NULL;
        }
    }

    return NULL;
}

int to_llvm_ir(ARGS_CONTEX* ctx) {
    FILE* outf = fopen("output.ll", "w");
    if (outf == NULL) {
        printf("Error: Could not open or create output.ll file.\n");
        return 1;
    }

    token_data_t* token_data = get_token_data();

    if (!token_data)
        raiseError("Missing variable. 'token_data'", "E0005");

    ASTNode* ast_root = parse(token_data->tokens, token_data->token_count, ctx);

    if (!ast_root || ast_root->type != NODE_PROGRAM) {
        fprintf(stderr, "Error: Invalid AST Root.\n");
        fclose(outf);
        return 1;
    }

    fprintf(outf, "; ModuleID = 'output.ll'\n");

    fprintf(outf, "declare i32 @putchar(i32)\n\n");

    for (int i = 0; i < ast_root->data.program.count; i++) {
        emit_globals_for_statement(ast_root->data.program.statements[i], outf);
    }

    fprintf(outf, "\n");
    fprintf(outf, "define void @cprint(i32 %%charasc) {\n");
    fprintf(outf, "entry:\n");
    fprintf(outf, "    %%0 = call i32 @putchar(i32 %%charasc)\n");
    fprintf(outf, "    ret void\n");
    fprintf(outf, "}\n\n");

    // Emit global variables (including those declared inside if/elseif/else/repeat)
    for (int i = 0; i < ast_root->data.program.count; i++) {
        emit_globals_for_statement(ast_root->data.program.statements[i], outf);
    }

    fprintf(outf, "\n");

    for (int i = 0; i < ast_root->data.program.count; i++) {
        ASTNode* stmt = ast_root->data.program.statements[i];
        if (stmt->type == NODE_FUN_DEF) {
            emit_function_definition(outf, stmt);
        }
    }

    fprintf(outf, "define i32 @main() {\n");
    fprintf(outf, "entry:\n");

    int register_count = 1;
    for (int i = 0; i < ast_root->data.program.count; i++) {
        ASTNode* stmt = ast_root->data.program.statements[i];
        if (stmt->type != NODE_FUN_DEF) {
            char* leftover = compile_node(outf, stmt, &register_count);
            if (leftover)
                free(leftover);
        }
    }

    free_ast(ast_root);

    fprintf(outf, "    ret i32 0\n");
    fprintf(outf, "}\n");

    fclose(outf);

    if (!hasArg(ctx, "-wE")) {
        system("python ./llvm/llvm.py");
        exit(0);
    }

    return 0;
}