#include <algorithm>
#include <functional>
#include <utility>
#include <variant>
#include <unordered_set>

#include "quant/ir/ir_gen.h"
#include "quant/attributes/attributes.h"
#include "quant/attributes/attr_lowering.h"
#include "quant/frontend/ast.h"
#include "qu-ir/ir.h"
#include "quant/support/symbol_path.h"
#include "utils/logger.h"

using namespace utils::logger;

namespace quant::codegen {

namespace {

constexpr uint32_t region_size = 1024 * 1024;

symb_t::Symbol* resolve_qualified(CompilerContext& ctx, const std::vector<std::string>& path) {
    if (path.empty()) return nullptr;
    if (path.size() == 1) return ctx.symbols.lookup(path[0]);

    auto* ns = ctx.symbols.get_current_namespace();
    while (ns) {
        auto* target = ns;
        for (size_t i = 0; i + 1 < path.size() && target; ++i) {
            auto it = target->children.find(path[i]);
            if (it == target->children.end()) {
                target = nullptr;
                break;
            }
            target = it->second;
        }
        if (target) {
            auto sym_it = target->symbols.find(path.back());
            if (sym_it != target->symbols.end()) {
                return sym_it->second;
            }
        }
        ns = ns->parent;
    }

    if (path.size() >= 2) {
        /* Enum::Variant (possibly namespace-qualified): resolve the enum
        first, then look the variant up in that enum only. A global
        bare-name fallback would pick an unrelated enum's variant. */
        std::vector<std::string> enum_path(path.begin(), path.end() - 1);
        if (auto* enum_sym = resolve_qualified(ctx, enum_path)) {
            if (auto* es = std::get_if<quant::symb_t::EnumSymbol>(&enum_sym->data)) {
                auto it = es->variant_symbols.find(path.back());
                if (it != es->variant_symbols.end()) {
                    return it->second;
                }
                return nullptr;
            }
        }
    }

    return ctx.symbols.lookup(support::join_namespace(path));
};

auto lookup_struct = [](CompilerContext& ctx, const std::string& struct_name) -> symb_t::Symbol* {
    return resolve_qualified(ctx, support::split_path(struct_name));
};

// Matches SemanticAnalyzer::canonicalize_struct_type so instantiated method
// names resolve the same way.
const ast::Type* canonicalize_ir_type(CompilerContext& ctx, const ast::Type* type) {
    if (!type) return type;

    if (type->kind == ast::TypeKind::Pointer && type->pointed) {
        const ast::Type* pointed = canonicalize_ir_type(ctx, type->pointed);
        return pointed != type->pointed ? ctx.types.get_pointer(pointed) : type;
    }
    if (type->kind == ast::TypeKind::Reference && type->pointed) {
        const ast::Type* pointed = canonicalize_ir_type(ctx, type->pointed);
        return pointed != type->pointed ? ctx.types.get_reference(pointed) : type;
    }
    if (type->kind != ast::TypeKind::Struct) return type;

    std::vector<const ast::Type*> new_args;
    bool args_changed = false;
    for (const ast::Type* arg : type->type_args) {
        const ast::Type* new_arg = canonicalize_ir_type(ctx, arg);
        new_args.push_back(new_arg);
        if (new_arg != arg) args_changed = true;
    }

    std::string base = type->struct_name;
    std::string unmangled;
    if (ctx.types.is_mangled_name(base, unmangled)) {
        base = unmangled;
    } else {
        auto dollar = base.find('$');
        if (dollar != std::string::npos) base = base.substr(0, dollar);
    }

    if (type->type_args.empty()) {
        auto* ss = ctx.symbols.struct_info(type);
        if (ss && !ss->qualified_name.empty()) return ctx.types.get_struct(ss->qualified_name);
    }
    if (base.find("::") != std::string::npos) {
        if (args_changed) {
            return ctx.types.get_generic_instantiation(base, new_args);
        }
        return type;
    }

    // Generic base names stay as written; non-generic structs get their
    // module qualifier.
    if (ctx.types.get_generic_struct(base)) {
        if (!args_changed) return type;
        return ctx.types.get_generic_instantiation(base, new_args);
    }

    std::string canonical_base;
    if (auto* sym = lookup_struct(ctx, base)) {
        if (!sym->owning_module.empty()) {
            canonical_base = support::join_namespace(sym->owning_module) +
                             "::" + base;
        }
    }
    if (canonical_base.empty()) return type;

    return ctx.types.get_struct(canonical_base);
}

int type_size(const ast::Type* t, CompilerContext* ctx = nullptr) {
    if (!t) return 0;
    switch (t->kind) {
        case ast::TypeKind::Bool:
        case ast::TypeKind::I8:
        case ast::TypeKind::U8:   return 1;
        case ast::TypeKind::I16:
        case ast::TypeKind::U16:  return 2;
        case ast::TypeKind::F32:
        case ast::TypeKind::I32:
        case ast::TypeKind::U32:
        case ast::TypeKind::Enum: return 4;
        case ast::TypeKind::F64:
        case ast::TypeKind::I64:
        case ast::TypeKind::U64:  return 8;
        case ast::TypeKind::Pointer: return 8;
        case ast::TypeKind::Reference: return 8;
        case ast::TypeKind::NullPtr: return 8;
        case ast::TypeKind::Struct: {
            if (!ctx) return 0;
            auto* sym = lookup_struct(*ctx, t->struct_name);
            if (!sym && !t->type_args.empty()) {
                if (ctx->types.try_instantiate(t->struct_name, t->type_args)) {
                    const auto* fields = ctx->types.get_struct_fields(t->struct_name);
                    if (fields) {
                        const auto* field_attrs = ctx->types.get_struct_field_attrs(t->struct_name);
                        ctx->symbols.declare_struct_global(
                            t->struct_name, *fields, {},
                            field_attrs ? *field_attrs : std::vector<std::vector<ast::Attribute>>{}
                        );
                        sym = lookup_struct(*ctx, t->struct_name);
                    }
                }
            }
            if (!sym) {
                // Fallback: check type context for imported structs
                const auto* fields = ctx->types.get_struct_fields(t->struct_name);
                if (fields) {
                    int total = 0;
                    for (const auto& field : *fields) {
                        const ast::Type* ft = field.second;
                        total += (ft && ft->kind == ast::TypeKind::Struct)
                            ? type_size(ft, ctx)
                            : 8;
                    }
                    // Empty structs still need an addressable slot so `&e`
                    // and by-value passing have a valid object. Keep it at
                    // one qword like every other field slot.
                    return total > 0 ? total : 8;
                }
                return 0;
            }
            auto* ss = std::get_if<quant::symb_t::StructSymbol>(&sym->data);
            if (!ss) return 0;
            int total = 0;
            for (size_t i = 0; i < ss->field_types.size(); ++i) {
                const ast::Type* ft = ss->field_types[i];
                if (ft && ft->kind == ast::TypeKind::Struct) {
                    total += type_size(ft, ctx);
                } else {
                    total += 8;  // each scalar field occupies an 8-byte qword
                }
            }
            // Empty structs still need an addressable slot so `&e`
            // and by-value passing have a valid object. Keep it at
            // one qword like every other field slot.
            return total > 0 ? total : 8;
        }
        default: return 0;
    }
}

// Byte offsets of each 8-byte qword in a struct's inline layout (flattened
// recursively for nested struct fields). Used for whole-struct copies.
std::vector<uint32_t> struct_flat_offsets(
    const ast::Type* t,
    CompilerContext& ctx
) {
    std::vector<uint32_t> out;
    std::function<void(const ast::Type*, uint32_t)> walk =
        [&](const ast::Type* ty, uint32_t base) {
            if (!ty || ty->kind != ast::TypeKind::Struct) {
                out.push_back(base);
                return;
            }
            auto* sym = lookup_struct(ctx, ty->struct_name);
            if (!sym && !ty->type_args.empty()) {
                if (ctx.types.try_instantiate(ty->struct_name, ty->type_args)) {
                    const auto* fields = ctx.types.get_struct_fields(ty->struct_name);
                    if (fields) {
                        const auto* field_attrs = ctx.types.get_struct_field_attrs(ty->struct_name);
                        ctx.symbols.declare_struct_global(
                            ty->struct_name, *fields, {},
                            field_attrs ? *field_attrs : std::vector<std::vector<ast::Attribute>>{}
                        );
                        sym = lookup_struct(ctx, ty->struct_name);
                    }
                }
            }
            auto* ss = sym ? std::get_if<quant::symb_t::StructSymbol>(&sym->data) : nullptr;
            if (!ss) return;
            uint32_t off = base;
            for (size_t i = 0; i < ss->field_types.size(); ++i) {
                const ast::Type* ft = ss->field_types[i];
                if (ft && ft->kind == ast::TypeKind::Struct) {
                    walk(ft, off);
                } else {
                    out.push_back(off);
                }
                off += (ft && ft->kind == ast::TypeKind::Struct) ? type_size(ft, &ctx) : 8;
            }
        };
    walk(t, 0);
    return out;
}

uint32_t struct_base_offset(
    const quant::symb_t::StructSymbol* ss,
    size_t index,
    CompilerContext& ctx
) {
    uint32_t offset = 0;
    for (size_t m = 0; m < index && m < ss->field_types.size(); ++m) {
        const ast::Type* ft = ss->field_types[m];
        offset += (ft && ft->kind == ast::TypeKind::Struct) ? type_size(ft, &ctx) : 8;
    }
    return offset;
}


template<class... Ts>
struct overloaded : Ts... {
    using Ts::operator()...;
};

template<class... Ts>
overloaded(Ts...) -> overloaded<Ts...>;

bool is_declaration_stmt(const ast::Stmt& stmt) {
    return std::holds_alternative<ast::FuncStmt>(stmt.kind) ||
           std::holds_alternative<ast::NamespaceStmt>(stmt.kind) ||
           std::holds_alternative<ast::StructDecl>(stmt.kind) ||
           std::holds_alternative<ast::EnumDecl>(stmt.kind) ||
           std::holds_alternative<ast::UsingStmt>(stmt.kind) ||
           std::holds_alternative<ast::DynamicStmt>(stmt.kind) ||
           std::holds_alternative<ast::VarDecl>(stmt.kind);
}

const ast::Type* symbol_type(const quant::symb_t::Symbol& sym) {
    if (const auto* v = std::get_if<quant::symb_t::VarSymbol>(&sym.data)) {
        return v->type;
    }
    if (const auto* a = std::get_if<quant::symb_t::FuncArgSymbol>(&sym.data)) {
        return a->type;
    }
    return nullptr;
}

bool symbol_is_mutable(const quant::symb_t::Symbol& sym) {
    if (const auto* v = std::get_if<quant::symb_t::VarSymbol>(&sym.data)) {
        return v->is_mut;
    }
    if (const auto* a = std::get_if<quant::symb_t::FuncArgSymbol>(&sym.data)) {
        return a->is_mut;
    }
    return false;
}

std::pair<uint32_t, const ast::Type*> resolve_struct_field(
    CompilerContext& ctx,
    const ast::Type* base_type,
    const std::string& field_name
) {
    if (!base_type) {
        ctx.errors.add("Field access base type is null"); return {};
    }

    // Auto-deref references and pointers
    if (base_type->kind == ast::TypeKind::Reference && base_type->pointed) {
        base_type = base_type->pointed;
    }
    if (base_type->kind == ast::TypeKind::Pointer && base_type->pointed) {
        base_type = base_type->pointed;
    }

    if (base_type->kind != ast::TypeKind::Struct) {
        ctx.errors.add("Field access on non-struct type"); return {};
    }

    auto* sym = lookup_struct(ctx, base_type->struct_name);
    if (!sym && !base_type->type_args.empty()) {
        if (ctx.types.try_instantiate(base_type->struct_name, base_type->type_args)) {
            const auto* fields = ctx.types.get_struct_fields(base_type->struct_name);
            if (fields) {
                const auto* field_attrs = ctx.types.get_struct_field_attrs(base_type->struct_name);
                ctx.symbols.declare_struct_global(
                    base_type->struct_name, *fields, {},
                    field_attrs ? *field_attrs : std::vector<std::vector<ast::Attribute>>{}
                );
                sym = lookup_struct(ctx, base_type->struct_name);
            }
        }
    }
    if (!sym) {
        ctx.errors.add("Unknown struct: " + base_type->struct_name); return {};
    }

    auto* ss = std::get_if<quant::symb_t::StructSymbol>(&sym->data);
    if (!ss) {
        ctx.errors.add("Invalid struct symbol: " + base_type->struct_name); return {};
    }

    for (size_t i = 0; i < ss->field_names.size(); ++i) {
        if (ss->field_names[i] == field_name) {
            return {
                struct_base_offset(ss, i, ctx),
                ss->field_types[i]
            };
        }
    }

    ctx.errors.add("Unknown field: " + field_name); return {};
}

// Resolve a struct's field directly by struct name (used for implicit
// receiver field access in methods). Returns {offset, field_type}.
std::pair<uint32_t, const ast::Type*> resolve_struct_field_by_name(
    CompilerContext& ctx,
    const std::string& struct_name,
    const std::string& field_name
) {
    auto* sym = lookup_struct(ctx, struct_name);
    if (!sym) return {};

    auto* ss = std::get_if<quant::symb_t::StructSymbol>(&sym->data);
    if (!ss) return {};

    for (size_t i = 0; i < ss->field_names.size(); ++i) {
        if (ss->field_names[i] == field_name) {
            return {
                struct_base_offset(ss, i, ctx),
                ss->field_types[i]
            };
        }
    }

    return {};
}

// True if `method_name` is declared as a method of `struct_name`.
bool struct_has_method(CompilerContext& ctx,
                       const std::string& struct_name,
                       const std::string& method_name) {
    auto* sym = lookup_struct(ctx, struct_name);
    if (!sym) return false;

    auto* ss = std::get_if<quant::symb_t::StructSymbol>(&sym->data);
    if (!ss) return false;

    return std::find(ss->method_names.begin(), ss->method_names.end(), method_name)
        != ss->method_names.end();
}

bool is_signed_int_kind(ast::TypeKind k) {
    return k >= ast::TypeKind::I8 && k <= ast::TypeKind::I64;
}

bool is_unsigned_int_kind(ast::TypeKind k) {
    return k >= ast::TypeKind::U8 && k <= ast::TypeKind::U64;
}

bool is_float_kind(ast::TypeKind k) {
    return k == ast::TypeKind::F32 || k == ast::TypeKind::F64;
}

bool is_numeric_kind(ast::TypeKind k) {
    return k >= ast::TypeKind::I8 && k <= ast::TypeKind::F64;
}

int numeric_size(ast::TypeKind k) {
    switch (k) {
        case ast::TypeKind::I8:   case ast::TypeKind::U8:   return 1;
        case ast::TypeKind::I16:  case ast::TypeKind::U16:  return 2;
        case ast::TypeKind::I32:  case ast::TypeKind::U32:
        case ast::TypeKind::F32:                             return 4;
        case ast::TypeKind::I64:  case ast::TypeKind::U64:
        case ast::TypeKind::F64:                             return 8;
        default:                                             return 0;
    }
}

// Usual arithmetic conversions for binary IR emission.
ast::TypeKind binary_common_kind(ast::TypeKind a, ast::TypeKind b) {
    if (a == b) return a;
    if (a == ast::TypeKind::F64 || b == ast::TypeKind::F64) return ast::TypeKind::F64;
    if (a == ast::TypeKind::F32 || b == ast::TypeKind::F32) return ast::TypeKind::F32;

    const int sa = numeric_size(a);
    const int sb = numeric_size(b);
    const bool sia = is_signed_int_kind(a);
    const bool sib = is_signed_int_kind(b);
    if (sia == sib) return (sa >= sb) ? a : b;
    if (sia) return (sa > sb) ? a : b;
    return (sb > sa) ? b : a;
}


} // namespace

// For runtime attributes. (Now there is no runtime attributes)
//void IRGenerator::emit_attr_lowering(const std::string& var_name) {
//    (void)var_name;
//}

//void IRGenerator::emit_attr_lowering(const std::string& var_name, const std::vector<ast::Attribute>& attrs) {
//    (void)var_name;
//    (void)attrs;
//}

IRGenerator::IRGenerator(CompilerContext& c)
    : ctx(c) {}

std::string IRGenerator::function_ir_key(const std::string& qname, const ast::FuncStmt& fn) {
    // The semantic pass records which canonical names are overloaded. Derive
    // the IR name from the declaration itself so pre-collection and body
    // generation always agree, regardless of symbol-table lookup context.
    if (!ctx.overloaded_function_names.count(qname)) return qname;

    std::vector<const ast::Type*> arg_types;
    arg_types.reserve(fn.args.size());
    for (const auto& arg : fn.args) arg_types.push_back(arg.type);
    return ctx.types.mangle_overload_name(qname, arg_types);
}

const symb_t::FuncOverload* IRGenerator::resolve_call_overload(const ast::CallExpr& node,
                                                               symb_t::Symbol& sym) {
    auto* fs = std::get_if<symb_t::FuncSymbol>(&sym.data);
    if (!fs || fs->overloads.empty()) return nullptr;
    if (fs->overloads.size() == 1) return &fs->overloads.front();

    std::string recorded = node.resolved_overload_name;
    if (current_func) {
        auto fit = ctx.overload_call_names.find(current_func->name);
        if (fit != ctx.overload_call_names.end()) {
            auto cit = fit->second.find(&node);
            if (cit != fit->second.end()) recorded = cit->second;
        }
    }

    if (!recorded.empty()) {
        if (auto* ov = const_cast<symb_t::FuncOverload*>(
                symb_t::find_overload_by_ir_name(*fs, recorded))) {
            return ov;
        }
    }
    return &fs->overloads.front();
}

uint32_t IRGenerator::resolve_function_name(const std::string& name) {
    auto it = function_ids.find(name);
    if (it != function_ids.end()) return it->second;
    ctx.errors.add("Undefined function: " + name);
    return 0;
}

uint32_t IRGenerator::new_reg() {
    return next_reg++;
}

uint32_t IRGenerator::new_label() {
    return next_label++;
}

uint32_t IRGenerator::new_local() {
    return next_local++;
}

void IRGenerator::emit(const IRInst& inst) {
    if (!current_func) {
        ctx.errors.add("No current IR function set"); return;
    }

    current_func->body.push_back(inst);
}

IRBinaryOp IRGenerator::map_op(ast::BinaryOp op) {
    switch (op) {
        case ast::BinaryOp::Add:  return IRBinaryOp::Add;
        case ast::BinaryOp::Sub:  return IRBinaryOp::Sub;
        case ast::BinaryOp::Mul:  return IRBinaryOp::Mul;
        case ast::BinaryOp::Div:  return IRBinaryOp::Div;
        case ast::BinaryOp::Eq:   return IRBinaryOp::Eq;
        case ast::BinaryOp::Neq:  return IRBinaryOp::NotEq;
        case ast::BinaryOp::Lt:   return IRBinaryOp::Lt;
        case ast::BinaryOp::Lte:  return IRBinaryOp::Lte;
        case ast::BinaryOp::Gt:   return IRBinaryOp::Gt;
        case ast::BinaryOp::Gte:  return IRBinaryOp::Gte;
        case ast::BinaryOp::BitAnd:   return IRBinaryOp::BitAnd;
        case ast::BinaryOp::BitOr:    return IRBinaryOp::BitOr;
        case ast::BinaryOp::LogicAnd: return IRBinaryOp::LogicAnd;
        case ast::BinaryOp::LogicOr:  return IRBinaryOp::LogicOr;
        default:
            ctx.errors.add("Unsupported binary op"); return IRBinaryOp::Add;
    }
}

void IRGenerator::gen_program(std::span<quant::modules::Module* const> modules) {
    entry = attrs::find_entry(modules);
    startup.clear();
    program.functions.clear();
    program.strings.clear();
    program.globals.clear();
    function_ids.clear();
    global_ids.clear();
    namespace_stack.clear();
    local_scopes.clear();
    type_scopes.clear();
    local_var_attrs.clear();

    next_reg = 0;
    next_label = 0;
    next_local = 0;
    current_terminated = false;
    current_func = nullptr;
    current_module = nullptr;

    auto register_function = [&](const std::string& qname) -> uint32_t {
        auto it = function_ids.find(qname);
        if (it != function_ids.end()) {
            return it->second;
        }

        const uint32_t id = static_cast<uint32_t>(program.functions.size());
        function_ids.emplace(qname, id);

        IRFunction fn;
        fn.id = id;
        fn.name = qname;
        program.functions.push_back(std::move(fn));

        return id;
    };

    // When using the pre-compiled static stdlib, track which function/global IDs
    // belong to std modules so we can mark them as extern later
    std::unordered_set<uint32_t> std_func_ids;
    std::unordered_set<uint32_t> std_global_ids;

    auto collect_functions_in_stmts =
        [&](auto&& self,
            const std::vector<ast::Stmt*>& stmts,
            const modules::Module* module) -> void
    {
        bool is_std = ctx.use_static_std && module->name.rfind("std::", 0) == 0;

        for (const auto* stmt : stmts) {
            if (!stmt) continue;

            std::visit(overloaded{
                [&](const ast::FuncStmt& fn) {
                    const std::string qname = support::qualify_name(
                        module->namespace_path,
                        namespace_stack,
                        fn.name
                    );
                    uint32_t id = register_function(function_ir_key(qname, fn));
                    if (is_std) std_func_ids.insert(id);
                },
                [&](const ast::StructDecl& str) {
                    // Register the struct's methods under
                    // <struct>::<method>; generic structs are skipped.
                    if (!str.type_params.empty()) {
                        return;
                    }
                    for (const auto& value : str.fields) {
                        const auto* fn = std::get_if<ast::FuncStmt>(&value);
                        if (!fn || !fn->type_params.empty()) continue;
                        const std::string qname = support::qualify_name(
                            module->namespace_path,
                            namespace_stack,
                            str.name + "::" + fn->name
                        );
                        uint32_t id = register_function(function_ir_key(qname, *fn));
                        if (is_std) std_func_ids.insert(id);
                    }
                },
                [&](const ast::NamespaceStmt& ns) {
                    namespace_stack.push_back(ns.name);
                    if (ns.body) {
                        self(self, ns.body->stmts, module);
                    }
                    namespace_stack.pop_back();
                },
                [&](const ast::DynamicStmt& d) {
                    // Register the onbegin/onend functions inside the dynamic
                    // body so IRGen can resolve calls to them.
                    if (d.body) self(self, d.body->stmts, module);
                },
                [&](const auto&) {}
            }, stmt->kind);
        }
    };

    for (auto* mod : modules) {
        if (!mod) continue;
        collect_functions_in_stmts(collect_functions_in_stmts, mod->ast, mod);
    }

    // Register concrete generic function instantiations
    for (const auto& inst : ctx.generic_instantiations) {
        const auto& fn = inst.stmt;
        const std::string fkey = fn.struct_name
            ? std::string(fn.struct_name) + "::" + fn.name
            : fn.name;
        register_function(fkey);
    }

    auto register_global = [&](const std::string& qname, const ast::Type* type) -> uint32_t {
        auto it = global_ids.find(qname);
        if (it != global_ids.end()) {
            return it->second;
        }

        uint32_t sz = type_size(type, &ctx);
        if (sz == 0) sz = 8;
        if (sz < 8) sz = 8;

        const uint32_t id = static_cast<uint32_t>(program.globals.size());
        global_ids.emplace(qname, id);

        IRGlobal g;
        g.name = qname;
        g.size = sz;
        program.globals.push_back(std::move(g));

        return id;
    };

    auto collect_globals_in_stmts =
        [&](auto&& self,
            const std::vector<ast::Stmt*>& stmts,
            const modules::Module* module) -> void
        {
            bool is_std = ctx.use_static_std && module->name.rfind("std::", 0) == 0;
            for (const auto* stmt : stmts) {
                if (!stmt) continue;

                std::visit(overloaded{
                    [&](const ast::VarDecl& v) {
                        auto* sym = ctx.symbols.lookup(v.name);
                        if (!sym) {
                            return;
                        }
                        auto* vs = std::get_if<quant::symb_t::VarSymbol>(&sym->data);
                        if (!vs) {
                            return;
                        }

                        const std::string qname = support::qualify_name(
                            sym->owning_module, {}, v.name
                        );
                        uint32_t gid = register_global(qname, vs->type);
                        if (is_std) std_global_ids.insert(gid);
                        if (ctx.symbols.has_lifecycle(vs->type))
                            startup.push_back({module, &v, nullptr});
                    },
                [&](const ast::NamespaceStmt& ns) {
                    namespace_stack.push_back(ns.name);
                    if (ns.body) {
                        self(self, ns.body->stmts, module);
                    }
                    namespace_stack.pop_back();
                },
                [&](const ast::DynamicStmt& d) {
                    if (d.body) self(self, d.body->stmts, module);
                    startup.push_back({module, nullptr, &d});
                },
                [&](const auto&) {}
            }, stmt->kind);
        }
    };

    for (auto* mod : modules) {
        if (!mod) continue;
        for (const auto& part : mod->namespace_path) {
            ctx.symbols.enter_namespace(part);
        }
        collect_globals_in_stmts(collect_globals_in_stmts, mod->ast, mod);
        for (size_t i = 0; i < mod->namespace_path.size(); ++i) {
            ctx.symbols.exit_namespace();
        }
    }

    for (auto* mod : modules) {
        if (!mod) continue;

        // Static stdlib is linked from .a, so skip its IR generation.
        if (ctx.use_static_std && mod->name.rfind("std::", 0) == 0) continue;

        gen_module(*mod);
    }

    // Mark static stdlib symbols as extern for linker resolution.
    if (ctx.use_static_std) {
        for (uint32_t id : std_func_ids)
            program.functions[id].is_extern = true;

        for (uint32_t id : std_global_ids)
            program.globals[id].is_extern = true;
    }

    // Generate IR for concrete generic instantiations
    for (const auto& inst : ctx.generic_instantiations) {
        const auto& fn = inst.stmt;
        const std::string fkey = fn.struct_name
            ? std::string(fn.struct_name) + "::" + fn.name
            : fn.name;
        auto it = function_ids.find(fkey);
        if (it == function_ids.end()) {
            ctx.errors.add("Generic instantiation not registered: " + fkey); return;
        }

        // Skip codegen for static stdlib generics.
        if (ctx.use_static_std && std_func_ids.count(it->second)) {
            program.functions[it->second].is_extern = true;
            continue;
        }

        IRFunction* saved_func = current_func;
        uint32_t saved_next_reg = next_reg;
        uint32_t saved_next_local = next_local;
        bool saved_terminated = current_terminated;
        auto saved_locals = local_scopes;
        auto saved_types = type_scopes;
        auto saved_generic_ns = generic_module_ns;

        current_func = &program.functions[it->second];
        current_func->body.clear();
        current_func->local_count = 0;
        current_func->temp_count = 0;
        current_func->extra_stack = 0;
        current_func->is_extern = fn.is_extern;

        current_func->is_entry = false;
        current_func_return_type = fn.return_type;

        // Methods of generic structs are generated through the same path; they
        // carry struct_name and receive a pointer to the struct instance as
        // their first argument (like non-generic methods).
        const bool is_method = fn.struct_name != nullptr;
        std::string saved_method_struct_name = std::move(current_method_struct_name);
        current_method_struct_name = is_method ? std::string(fn.struct_name) : std::string();

        // Sret: return struct via hidden pointer arg
        const bool is_sret = fn.return_type &&
                             fn.return_type->kind == ast::TypeKind::Struct;
        current_func->sret = is_sret;
        current_func->arg_count = static_cast<uint32_t>(fn.args.size())
            + (is_sret ? 1 : 0) + (is_method ? 1 : 0);

    next_reg = 0;
    next_local = 0;
    current_terminated = false;

        local_scopes.clear();
        type_scopes.clear();
        local_scopes.emplace_back();
        type_scopes.emplace_back();

        if (is_method) {
            const uint32_t self_local = new_local();
            local_scopes.back()["this"] = self_local;
            type_scopes.back()["this"] = nullptr;
        }

        if (is_sret) {
            const uint32_t sret_local = new_local();
            local_scopes.back()["__sret_ptr"] = sret_local;
            type_scopes.back()["__sret_ptr"] = nullptr;
        }

        for (const auto& arg : fn.args) {
            const uint32_t local = new_local();
            local_scopes.back()[arg.name] = local;
            type_scopes.back()[arg.name] = arg.type;
        }

        if (fn.is_extern) {
            current_func = saved_func;
            next_reg = saved_next_reg;
            next_local = saved_next_local;
            current_terminated = saved_terminated;
            local_scopes = std::move(saved_locals);
            type_scopes = std::move(saved_types);
            current_method_struct_name = std::move(saved_method_struct_name);
            continue;
        }

        if (fn.body) {
            // Resolve unqualified names in the generic body from its defining
            // module's namespace, not the instantiation call site's module.
            generic_module_ns = inst.module_namespace;
            auto* saved_type_subst = current_type_subst;
            current_type_subst = &inst.type_subst;
            auto* saved_sym_ns = ctx.symbols.get_current_namespace();
            if (!inst.module_namespace.empty()) {
                ctx.symbols.set_current_namespace(ctx.symbols.create_namespace_path(inst.module_namespace));
            }
            gen_body(fn);
            ctx.symbols.set_current_namespace(saved_sym_ns);
            current_type_subst = saved_type_subst;
            generic_module_ns = saved_generic_ns;
        }

        if (!current_terminated) {
            if (fn.return_type && fn.return_type->kind == ast::TypeKind::Void) {
                const uint32_t zero = new_reg();
                emit(IRLoadConst{ zero, 0 });
                emit(IRReturn{ zero });
                current_terminated = true;
            } else {
                ctx.errors.add("Missing return in non-void generic function: " + fn.name); return;
            }
        }

        current_func->local_count = next_local;
        current_func->temp_count = next_reg;

        current_func = saved_func;
        next_reg = saved_next_reg;
        next_local = saved_next_local;
        current_terminated = saved_terminated;
        local_scopes = std::move(saved_locals);
        type_scopes = std::move(saved_types);
        current_method_struct_name = std::move(saved_method_struct_name);
    }
}
void IRGenerator::gen_module(const quant::modules::Module& mod) {
    auto saved_namespace = namespace_stack;
    auto saved_module = current_module;

    current_module = &mod;
    namespace_stack.clear();

    // Enter the module's namespace so symbol lookups (e.g. struct types) can find them
    for (const auto& part : mod.namespace_path) {
        ctx.symbols.enter_namespace(part);
    }

    for (const auto* stmt : mod.ast) {
        if (!stmt) continue;

        ErrorLocationScope location_scope(ctx.errors, stmt->loc);

        if (std::holds_alternative<ast::LoadStmt>(stmt->kind) ||
            std::holds_alternative<ast::ModuleDecl>(stmt->kind) ||
            std::holds_alternative<ast::UsingStmt>(stmt->kind)) {
            continue;
        }

        if (!is_declaration_stmt(*stmt)) {
            ctx.errors.add("Top-level executable statements are not supported without __toplevel"); return;
        }

        gen_stmt(*stmt);
    }

    // Exit the module's namespace
    for (size_t i = 0; i < mod.namespace_path.size(); ++i) {
        ctx.symbols.exit_namespace();
    }

    current_module = saved_module;
    namespace_stack = std::move(saved_namespace);
}

void IRGenerator::gen_function(const ast::FuncStmt& func) {
    const std::string fn_key = func.struct_name ? std::string(func.struct_name) + "::" + func.name : func.name;
    const std::string qname = support::qualify_name(current_module->namespace_path, namespace_stack, fn_key);

    const std::string ir_key = function_ir_key(qname, func);
    auto it = function_ids.find(ir_key);
    if (it == function_ids.end()) {
        ctx.errors.add("Function was not pre-collected: " + ir_key); return;
    }

    // Generic functions cannot be codegened without concrete type args
    if (!func.type_params.empty()) {
        return;
    }

    const bool is_method = func.struct_name != nullptr;

    IRFunction* saved_func = current_func;
    uint32_t saved_next_reg = next_reg;
    uint32_t saved_next_local = next_local;
    bool saved_terminated = current_terminated;
    auto saved_namespace = namespace_stack;
    auto saved_locals = local_scopes;
    auto saved_types = type_scopes;
    std::string saved_method_struct_name = std::move(current_method_struct_name);
    current_method_struct_name = is_method ? std::string(func.struct_name) : std::string();

    current_func = &program.functions[it->second];
    current_func->body.clear();
    current_func->local_count = 0;
    current_func->temp_count = 0;
    current_func->extra_stack = 0;
    current_func->is_extern = func.is_extern;
    current_func_return_type = func.return_type;

    current_func->is_entry = false;
    current_func->syscall_number = -1;
    current_func->import_dll.clear();
    current_func->import_name.clear();
    for (const auto& attr : func.attributes) {
        if (attr.name == "entry") {
            current_func->is_entry = true;
        } else if (attr.name == "syscall" && !attr.args.empty()) {
            if (const auto* num = std::get_if<ast::IntExpr>(&attr.args[0]->kind)) {
                current_func->syscall_number = num->value;
            }
        } else if (attr.name == "export" && !attr.args.empty()) {
            if (const auto* se = std::get_if<ast::StringExpr>(&attr.args[0]->kind)) {
                current_func->export_name = se->value;
            }
        } else if (attr.name == "import" && !attr.args.empty()) {
            if (const auto* se = std::get_if<ast::StringExpr>(&attr.args[0]->kind)) {
                current_func->import_dll = se->value;
                if (attr.args.size() > 1) {
                    if (const auto* se2 = std::get_if<ast::StringExpr>(&attr.args[1]->kind)) {
                        current_func->import_name = se2->value;
                    }
                }
            }
        }
    }

    // Sret: return struct via hidden pointer arg
    const bool is_sret = func.return_type &&
                         func.return_type->kind == ast::TypeKind::Struct;
    current_func->sret = is_sret;
    current_func->arg_count = static_cast<uint32_t>(func.args.size()) + (is_sret ? 1 : 0) + (is_method ? 1 : 0);

    next_reg = 0;
    next_local = 0;
    current_terminated = false;

    local_scopes.clear();
    type_scopes.clear();
    local_scopes.emplace_back();
    type_scopes.emplace_back();

    // Methods receive a pointer to the struct instance as their first
    // argument (arg slot 0), before any user arguments or the sret pointer.
    if (is_method) {
        const uint32_t self_local = new_local();
        local_scopes.back()["this"] = self_local;
        type_scopes.back()["this"] = nullptr;
    }

    if (is_sret) {
        const uint32_t sret_local = new_local();
        local_scopes.back()["__sret_ptr"] = sret_local;
        type_scopes.back()["__sret_ptr"] = nullptr;
    }

    for (const auto& arg : func.args) {
        const uint32_t local = new_local();
        local_scopes.back()[arg.name] = local;
        type_scopes.back()[arg.name] = arg.type;
    }

    // A declaration without a body is a forward declaration. The definition
    // (when present) reuses the same pre-collected function id and fills in
    // the body; until then the slot must not look like a concrete definition.
    if (func.is_extern || !func.body) {
        if (!func.body) current_func->is_extern = true;
        current_func = saved_func;
        next_reg = saved_next_reg;
        next_local = saved_next_local;
        current_terminated = saved_terminated;
        namespace_stack = std::move(saved_namespace);
        local_scopes = std::move(saved_locals);
        type_scopes = std::move(saved_types);
        current_method_struct_name = std::move(saved_method_struct_name);
        return;
    }

    if (func.body) {
        gen_body(func);
    }

    if (!current_terminated) {
        if (func.return_type && func.return_type->kind == ast::TypeKind::Void) {
            const uint32_t zero = new_reg();
            emit(IRLoadConst{ zero, 0 });
            emit(IRReturn{ zero });
            current_terminated = true;
        } else {
            ctx.errors.add("Missing return in non-void function: " + func.name); return;
        }
    }

    current_func->local_count = next_local;
    current_func->temp_count = next_reg;

    current_func = saved_func;
    next_reg = saved_next_reg;
    next_local = saved_next_local;
    current_terminated = saved_terminated;
    namespace_stack = std::move(saved_namespace);
    local_scopes = std::move(saved_locals);
    type_scopes = std::move(saved_types);
    current_method_struct_name = std::move(saved_method_struct_name);
}

void IRGenerator::gen_body(const ast::FuncStmt& fn) {
    if (&fn == entry) gen_startup();
    for (const auto& arg : fn.args)
        register_struct_dtor(local_scopes.back().at(arg.name), arg.type);
    gen_block(*fn.body);
    if (!current_terminated) emit_dtors_to(0);
    dtor_stack.clear();
}

void IRGenerator::gen_startup() {
    auto* saved_module = current_module;
    auto* saved_ns = ctx.symbols.get_current_namespace();
    for (const auto& item : startup) {
        current_module = item.module;
        const auto& path = item.module->namespace_path;
        ctx.symbols.set_current_namespace(ctx.symbols.create_namespace_path(path));
        if (item.hooks) {
            const auto begin = support::qualify_name(path, {}, item.hooks->on_begin_func->name);
            const auto end = support::qualify_name(path, {}, item.hooks->on_end_func->name);
            emit(IRCall{new_reg(), resolve_function_name(begin), {}, false});
            dtor_stack.push_back({resolve_function_name(end), nullptr, Cleanup::Hook});
            continue;
        }
        const auto& var = *item.var;
        const auto* type = canonicalize_ir_type(ctx, var.type);
        const auto ptr = new_reg();
        emit(IRLoadGlobalAddr{ptr, global_ids.at(support::qualify_name(path, {}, var.name))});
        const auto mark = dtor_stack.size();
        if (var.value) copy_struct(ptr, gen_expr_as(*var.value, type), type);
        else emit_struct_ctor(ptr, type, true);
        finish_temporaries(mark);
        const Local local = new_local();
        emit(IRStoreLocal{local, ptr});
        register_struct_dtor(local, type);
    }
    ctx.symbols.set_current_namespace(saved_ns);
    current_module = saved_module;
}

void IRGenerator::gen_block(const ast::Block& block) {
    const bool outer_terminated = current_terminated;
    current_terminated = false;

    local_scopes.emplace_back();
    type_scopes.emplace_back();
    dtor_scope_marks.push_back(dtor_stack.size());

    for (const auto* stmt : block.stmts) {
        if (!stmt || current_terminated) break;
        gen_stmt(*stmt);
    }

    const bool block_terminated = current_terminated;
    if (!block_terminated) 
        emit_dtors_to(dtor_scope_marks.back());
    dtor_stack.resize(dtor_scope_marks.back());
    dtor_scope_marks.pop_back();

    type_scopes.pop_back();
    local_scopes.pop_back();

    current_terminated = outer_terminated || block_terminated;
}

void IRGenerator::gen_stmt(const ast::Stmt& stmt) {
    if (current_terminated) {
        return;
    }

    ErrorLocationScope location_scope(ctx.errors, stmt.loc);

    std::visit(overloaded{
        [&](const ast::ExprStmt& node) {
            if (node.expr) {
                const size_t mark = dtor_stack.size();
                (void)gen_expr(*node.expr);
                finish_temporaries(mark);
            }
        },

        [&](const ast::VarDecl& node) {
            if (!current_func) {
                // Top-level globals are handled by the collection pass in gen_program.
                return;
            }
            if (!node.type) {
                ctx.errors.add("Variable declaration missing type: " + node.name); return;
            }

            const Local local = new_local();
            const auto* type = node.type;
            if (current_type_subst) type = ctx.types.substitute_type(type, *current_type_subst);
            type = canonicalize_ir_type(ctx, type);
            const size_t mark = dtor_stack.size();
            if (type->kind == ast::TypeKind::Struct) {
                const int size = type_size(type, &ctx);
                if (size <= 0) {
                    ctx.errors.add("Unknown struct layout: " + type->struct_name);
                    return;
                }
                current_func->extra_stack += size;
                const Reg ptr = new_reg();
                emit(IRAlloca{ptr, static_cast<uint32_t>(current_func->extra_stack)});
                emit(IRStoreLocal{local, ptr});
                if (node.value) copy_struct(ptr, gen_expr_as(*node.value, type), type);
                else emit_struct_ctor(ptr, type, true);
            } else if (node.value) {
                emit(IRStoreLocal{local, gen_expr_as(*node.value, type)});
            }
            finish_temporaries(mark);
            local_scopes.back()[node.name] = local;
            type_scopes.back()[node.name] = type;
            local_var_attrs[node.name] = node.attributes;
            register_struct_dtor(local, type);
            if (!region_stack.empty() && region_stack.back().depth == dtor_scope_marks.size() &&
                ctx.symbols.has_lifecycle(type, true)) {
                const Local snapshot = new_local();
                const Reg head = new_reg();
                emit(IRLoadLocal{head, region_stack.back().head});
                emit(IRStoreLocal{snapshot, head});
                const auto index = static_cast<Local>(region_stack.size() - 1);
                dtor_stack.push_back({index, nullptr, Cleanup::Arrays, false, snapshot});
            }
        },

        [&](const ast::ReturnStmt& node) {
            if (!current_func) {
                ctx.errors.add("Return outside function"); return;
            }

            const auto saved_dtors = dtor_stack;
            const size_t saved_mark = dtor_scope_marks.back();
            dtor_scope_marks.back() = 0;
            if (current_func->sret && node.value) {
                uint32_t sret_local = 0;
                bool found = false;
                for (int i = static_cast<int>(local_scopes.size()) - 1; i >= 0; --i) {
                    auto it = local_scopes[i].find("__sret_ptr");
                    if (it != local_scopes[i].end()) { sret_local = it->second; found = true; break; }
                }
                if (!found) { ctx.errors.add("sret pointer not found"); return; }
                const uint32_t sret_ptr = new_reg();
                emit(IRLoadLocal{ sret_ptr, sret_local });

                const Reg result = gen_expr_as(*node.value, current_func_return_type);
                copy_struct(sret_ptr, result, current_func_return_type);
                emit_dtors_to(0);
                const uint32_t zero = new_reg();
                emit(IRLoadConst{ zero, 0 });
                emit(IRReturn{ zero });
            } else if (node.value) {
                const auto* ref = std::get_if<ast::UnaryExpr>(&node.value->kind);
                if (ref && ref->op == ast::UnaryOp::AddrOf && owner(*ref->operand))
                    ctx.errors.add("Cannot return the address of a local owner");
                const uint32_t value = gen_expr_as(*node.value, current_func_return_type);
                emit_dtors_to(0);
                emit(IRReturn{ value });
            } else {
                emit_dtors_to(0);
                const uint32_t zero = new_reg();
                emit(IRLoadConst{ zero, 0 });
                emit(IRReturn{ zero });
            }

            dtor_stack = saved_dtors;
            dtor_scope_marks.back() = saved_mark;
            current_terminated = true;
        },

        [&](const ast::BreakStmt&) {
            if (break_labels.empty()) {
                ctx.errors.add("'break' must be inside a loop or switch");
                return;
            }
            has_break.back() = true;
            emit_dtors_to(break_dtor_marks.back());
            emit(IRJump{ break_labels.back() });
            current_terminated = true;
        },

        [&](const ast::ContinueStmt&) {
            if (continue_labels.empty()) {
                ctx.errors.add("'continue' must be inside a loop");
                return;
            }
            emit_dtors_to(continue_dtor_marks.back());
            emit(IRJump{ continue_labels.back() });
            current_terminated = true;
        },

        [&](const ast::IfStmt& node) {
            if (!node.condition) {
                ctx.errors.add("If statement missing condition"); return;
            }

            const uint32_t cond = gen_condition(*node.condition);

            const uint32_t then_label = new_label();
            const uint32_t end_label  = new_label();

            const bool has_else_if = node.else_if != nullptr;
            const bool has_else = node.else_block != nullptr;
            const uint32_t else_label = (has_else || has_else_if) ? new_label() : end_label;

            emit(IRBranch{
                cond,
                then_label,
                else_label
            });

            emit(IRLabel{ then_label });
            current_terminated = false;
            if (node.then_block) {
                gen_block(*node.then_block);
            }

            bool all_terminated = current_terminated;
            if (!all_terminated) {
                emit(IRJump{ end_label });
            }

            bool has_default = false;
            if (has_else_if) {
                emit(IRLabel{ else_label });
                current_terminated = false;

                for (auto* ei = node.else_if; ei; ei = ei->next) {
                    const uint32_t ei_cond = gen_condition(*ei->condition);
                    const uint32_t ei_then = new_label();
                    const bool has_rest = ei->next || ei->else_block;
                    const uint32_t ei_else = has_rest ? new_label() : end_label;
                    emit(IRBranch{ ei_cond, ei_then, ei_else });

                    emit(IRLabel{ ei_then });
                    current_terminated = false;
                    if (ei->then_block) {
                        gen_block(*ei->then_block);
                    }
                    all_terminated = all_terminated && current_terminated;
                    if (!current_terminated) {
                        emit(IRJump{ end_label });
                    }

                    if (ei->next) {
                        emit(IRLabel{ ei_else });
                        continue;
                    }

                    if (ei->else_block) {
                        emit(IRLabel{ ei_else });
                        current_terminated = false;
                        gen_block(*ei->else_block);
                        all_terminated = all_terminated && current_terminated;
                        if (!current_terminated) {
                            emit(IRJump{ end_label });
                        }
                        has_default = true;
                    }
                }
            } else if (has_else) {
                emit(IRLabel{ else_label });
                current_terminated = false;
                gen_block(*node.else_block);
                all_terminated = all_terminated && current_terminated;
                if (!current_terminated) {
                    emit(IRJump{ end_label });
                }
                has_default = true;
            }

            emit(IRLabel{ end_label });
            current_terminated = has_default && all_terminated;
        },

        [&](const ast::WhileStmt& node) {
            if (!node.condition) {
                ctx.errors.add("While statement missing condition"); return;
            }

            const uint32_t cond_label = new_label();
            const uint32_t body_label = new_label();
            const uint32_t end_label  = new_label();
            // For a desugared 'for' loop, 'continue' must run the step before
            // the condition re-check, so it targets a label placed right
            // before the step instead of the loop head.
            const bool has_step = node.for_step != nullptr;
            const uint32_t continue_label = has_step ? new_label() : cond_label;

            emit(IRJump{ cond_label });

            emit(IRLabel{ cond_label });
            const uint32_t cond = gen_condition(*node.condition);
            emit(IRBranch{ cond, body_label, end_label });

            emit(IRLabel{ body_label });
            current_terminated = false;
            break_labels.push_back(end_label);
            has_break.push_back(false);
            continue_labels.push_back(continue_label);
            break_dtor_marks.push_back(dtor_stack.size());
            continue_dtor_marks.push_back(dtor_stack.size());
            if (node.body) {
                gen_block(*node.body);
            }
            continue_dtor_marks.pop_back();
            break_dtor_marks.pop_back();
            continue_labels.pop_back();
            break_labels.pop_back();
            has_break.pop_back();

            if (has_step) {
                emit(IRLabel{ continue_label });
                (void)gen_condition(*node.for_step);
                current_terminated = false;
            }

            if (!current_terminated) {
                emit(IRJump{ cond_label });
            }

            emit(IRLabel{ end_label });
            current_terminated = false;
        },

        [&](const ast::BlockStmt& node) {
            if (node.body) {
                gen_block(*node.body);
            }
        },

        [&](const ast::SwitchStmt& node) {
            if (!node.condition) {
                ctx.errors.add("Switch statement missing condition"); return;
            }

            ast::TypeKind tk = ast::TypeKind::I32;
            if (const ast::Type* cond_type = expr_static_type(*node.condition)) {
                tk = cond_type->kind;
            } else if (node.condition->resolved_type) {
                tk = node.condition->resolved_type->kind;
            }

            const uint32_t cond = gen_condition(*node.condition);

            const uint32_t end_label = new_label();
            emit(IRLabel{ new_label() });   // entry point of the first case check

            bool all_terminated = true;

            break_labels.push_back(end_label);
            has_break.push_back(false);
            break_dtor_marks.push_back(dtor_stack.size());

            for (const auto& cs : node.cases) {
                if (cs.values.empty() || cs.const_values.size() != cs.values.size()) {
                    ctx.errors.add("Case is missing a value"); return;
                }

                const uint32_t body_label = new_label();
                const uint32_t after_label = new_label(); // entry to the next group / default

                for (size_t i = 0; i < cs.values.size(); ++i) {
                    if (!cs.const_values[i]) {
                        ctx.errors.add("Case value was not resolved to a constant"); return;
                    }

                    const uint32_t case_const = new_reg();
                    emit(IRLoadConst{ case_const, *cs.const_values[i] });

                    const uint32_t cmp = new_reg();
                    emit(IRBinary{ IRBinaryOp::Eq, cmp, cond, case_const, tk });

                    if (i + 1 < cs.values.size()) {
                        const uint32_t mid = new_label();
                        emit(IRBranch{ cmp, body_label, mid });
                        emit(IRLabel{ mid });
                    } else {
                        emit(IRBranch{ cmp, body_label, after_label });
                    }
                }

                emit(IRLabel{ body_label });
                current_terminated = false;
                if (cs.body) {
                    gen_block(*cs.body);
                }
                all_terminated = all_terminated && current_terminated;
                if (!current_terminated) {
                    emit(IRJump{ end_label });
                }

                emit(IRLabel{ after_label });
            }

            bool has_default = node.default_block != nullptr;
            if (has_default) {
                current_terminated = false;
                gen_block(*node.default_block);
                all_terminated = all_terminated && current_terminated;
                if (!current_terminated) {
                    emit(IRJump{ end_label });
                }
            }

            emit(IRLabel{ end_label });
            current_terminated = has_default && all_terminated && !has_break.back();

            break_dtor_marks.pop_back();
            break_labels.pop_back();
            has_break.pop_back();
        },

        [&](const ast::StructDecl& str) {
            // Compile-time only, except the struct's methods. Generic structs
            // are skipped here: their methods are monomorphized per concrete
            // instantiation and generated from ctx.generic_instantiations.
            if (!str.type_params.empty()) {
                return;
            }
            for (const auto& value : str.fields) {
                if (const auto* fn = std::get_if<ast::FuncStmt>(&value)) {
                    gen_function(*fn);
                }
            }
        },

        [&](const ast::EnumDecl&) {
            // Compile-time only.
        },

        [&](const ast::FuncStmt& fn) {
            gen_function(fn);
        },

        [&](const ast::NamespaceStmt& ns) {
            namespace_stack.push_back(ns.name);
            ctx.symbols.enter_namespace(ns.name);

            const bool saved_terminated = current_terminated;

            if (ns.body) {
                for (const auto* child : ns.body->stmts) {
                    if (!child) {
                        continue;
                    }

                    if (!is_declaration_stmt(*child)) {
                        ctx.errors.add("Namespace scopes may only contain declarations"); return;
                    }

                    gen_stmt(*child);
                }
            }

            current_terminated = saved_terminated;
            ctx.symbols.exit_namespace();
            namespace_stack.pop_back();
        },
        [&](const ast::LoadStmt&) {
            // compile-time only
        },
        [&](const ast::UsingStmt&) {
            // compile-time only
        },

        [&](const ast::RegionStmt& node) {
            gen_region(node);
        },

        [&](const ast::DynamicStmt& d) {
            // Only the body's statements need emitting. The rest is handled
            // by function collection and global generation.
            if (d.body) {
                for (const auto* child : d.body->stmts) {
                    if (child)
                        gen_stmt(*child);
                }
            }
        },

        [&](const auto&) {
            ctx.errors.add("Unsupported statement node in IR generation"); return;
        }
    }, stmt.kind);
}

void IRGenerator::gen_region(const ast::RegionStmt& reg) {
    if (!current_func) {
        ctx.errors.add("Region outside function"); return;
    }

    if (current_func) current_func->extra_stack += 24;
    Local region_local = new_local();
    Reg struct_ptr = new_reg();
    emit(IRAlloca{struct_ptr, static_cast<uint32_t>(current_func->extra_stack)});
    emit(IRStoreLocal{region_local, struct_ptr});

    const Local head = new_local();
    const Reg zero = new_reg();
    emit(IRLoadConst{zero, 0});
    emit(IRStoreLocal{head, zero});
    emit(IRRegionBegin{region_local, region_size});
    const Reg data = new_reg();
    const Reg mapped = new_reg();
    emit(IRGetField{data, struct_ptr, 0});
    emit(IRBinary{IRBinaryOp::Gt, mapped, data, zero, TypeKind::I64});
    check_region(mapped, region_local);
    dtor_stack.push_back({static_cast<Local>(region_stack.size()), nullptr, Cleanup::Region});
    region_stack.push_back({region_local, head, new_local(), new_local(), new_label(),
                            dtor_scope_marks.size() + 1, {}, {}});
    if (reg.body) gen_block(*reg.body);
    if (!current_terminated) emit_dtors_to(dtor_stack.size() - 1);
    emit_region_cleanup(region_stack.back());
    dtor_stack.pop_back();
    region_stack.pop_back();
}

Reg IRGenerator::field_address(Reg base, uint32_t offset) {
    if (!offset) return base;
    const Reg off = new_reg();
    const Reg ptr = new_reg();
    emit(IRLoadConst{off, offset});
    emit(IRBinary{IRBinaryOp::Add, ptr, base, off, TypeKind::U64});
    return ptr;
}

void IRGenerator::copy_struct(Reg dst, Reg src, const ast::Type* type) {
    for (uint32_t offset : struct_flat_offsets(type, ctx)) {
        const Reg part = new_reg();
        emit(IRGetField{part, src, offset});
        emit(IRSetField{dst, part, offset});
    }
}

void IRGenerator::emit_struct_hook(Reg ptr, const ast::Type* type, bool destroy) {
    const auto* ss = ctx.symbols.struct_info(type);
    if (!ss) return;
    const auto& method = destroy ? ss->dtor_method : ss->ctor_method;
    if (method.empty()) return;
    const auto& base = ss->qualified_name.empty() ? type->struct_name : ss->qualified_name;
    std::string name = base + "::" + method;
    if (ctx.overloaded_function_names.count(name))
        name = ctx.types.mangle_overload_name(name, {});
    emit(IRCall{new_reg(), resolve_function_name(name), {ptr}, false});
}

void IRGenerator::emit_struct_ctor(Reg ptr, const ast::Type* type, bool defaults) {
    const auto* ss = ctx.symbols.struct_info(type);
    if (!ss) return;
    const Reg zero = new_reg();
    emit(IRLoadConst{zero, 0});
    for (size_t i = 0; i < ss->field_types.size(); ++i) {
        const auto* field = ss->field_types[i];
        const uint32_t off = struct_base_offset(ss, i, ctx);
        const auto* init = i < ss->field_defaults.size() ? ss->field_defaults[i]
            : ctx.types.get_field_default_value(type->struct_name, ss->field_names[i]);
        if (defaults && init) {
            const Reg value = gen_expr_as(*init, field);
            if (field->kind == TypeKind::Struct) copy_struct(field_address(ptr, off), value, field);
            else emit(IRSetField{ptr, value, off});
        } else if (field->kind == TypeKind::Struct) {
            emit_struct_ctor(field_address(ptr, off), field, defaults);
        } else {
            emit(IRSetField{ptr, zero, off});
        }
    }
    emit_struct_hook(ptr, type, false);
}

void IRGenerator::emit_struct_dtor(Reg ptr, const ast::Type* type) {
    const auto* ss = ctx.symbols.struct_info(type);
    if (!ss) return;
    emit_struct_hook(ptr, type, true);
    for (size_t i = ss->field_types.size(); i-- > 0;) {
        const auto* field = ss->field_types[i];
        if (ctx.symbols.has_lifecycle(field, true))
            emit_struct_dtor(field_address(ptr, struct_base_offset(ss, i, ctx)), field);
    }
}

void IRGenerator::register_struct_dtor(Local local, const ast::Type* type) {
    if (ctx.symbols.has_lifecycle(type, true)) dtor_stack.push_back({local, type});
}

void IRGenerator::emit_dtors_to(size_t mark) {
    for (size_t i = dtor_stack.size(); i > mark; --i) {
        const auto& e = dtor_stack[i - 1];
        if (e.moved) continue;
        if (e.kind == Cleanup::Region || e.kind == Cleanup::Arrays) {
            auto& region = region_stack[e.local];
            const Reg limit = new_reg();
            if (e.kind == Cleanup::Arrays) emit(IRLoadLocal{limit, e.snapshot});
            else emit(IRLoadConst{limit, 0});
            drain_arrays(region, limit);
            if (e.kind == Cleanup::Region) emit(IRRegionEnd{region.region_local});
        } else if (e.kind == Cleanup::Hook) {
            emit(IRCall{new_reg(), e.local, {}, false});
        } else {
            const Reg ptr = new_reg();
            emit(IRLoadLocal{ptr, e.local});
            emit_struct_dtor(ptr, e.type);
        }
    }
}

void IRGenerator::finish_temporaries(size_t mark) {
    emit_dtors_to(mark);
    dtor_stack.resize(mark);
    for (auto& e : dtor_stack) {
        if (e.borrow == Borrow::Expression) e.borrow = Borrow::None;
    }
}

Reg IRGenerator::gen_condition(const ast::Expr& expr) {
    const size_t mark = dtor_stack.size();
    dtor_scope_marks.push_back(mark);
    const Reg value = gen_expr(expr);
    finish_temporaries(mark);
    dtor_scope_marks.pop_back();
    return value;
}

void IRGenerator::check_live(Local local, const std::string& name) {
    for (const auto& e : dtor_stack) {
        if (e.local == local && e.moved)
            ctx.errors.add("Use after ownership transfer: " + name);
    }
}

IRGenerator::DtorEntry* IRGenerator::owner(const ast::Expr& expr) {
    const auto* var = std::get_if<ast::VarExpr>(&expr.kind);
    if (!var) return nullptr;
    for (auto scope = local_scopes.rbegin(); scope != local_scopes.rend(); ++scope) {
        auto it = scope->find(var->name);
        if (it == scope->end()) continue;
        for (auto& e : dtor_stack) {
            if (e.kind == Cleanup::Object && e.local == it->second) return &e;
        }
        break;
    }
    return nullptr;
}

void IRGenerator::transfer(const ast::Expr& expr) {
    if (std::holds_alternative<ast::StructInitExpr>(expr.kind) ||
        std::holds_alternative<ast::CallExpr>(expr.kind)) return;
    auto* e = owner(expr);
    if (!e) {
        ctx.errors.add(expr.loc, "Ownership transfer requires a whole local or a fresh value");
    } else if (e->borrow != Borrow::None) {
        ctx.errors.add(expr.loc, "Cannot transfer a borrowed owner");
    } else if (dtor_scope_marks.size() > 1 && e < dtor_stack.data() + dtor_scope_marks.back()) {
        ctx.errors.add(expr.loc, "Cannot transfer an outer owner on a conditional or repeated path");
    } else {
        e->moved = true;
    }
}

void IRGenerator::check_region(Reg valid, Local region) {
    const Label ok = new_label();
    const Label failed = new_label();
    emit(IRBranch{valid, ok, failed});
    emit(IRLabel{failed});
    // Use the backend's existing fatal region exhaustion path.
    const Reg excess = new_reg();
    emit(IRLoadConst{excess, region_size + 1});
    emit(IRRegionAlloc{new_reg(), excess, region});
    emit(IRLabel{ok});
}

Reg IRGenerator::gen_typed_alloc(const ast::Type* type, Reg count) {
    const int size = type_size(type, &ctx);
    if (size <= 0) {
        ctx.errors.add("Cannot allocate element of unknown size");
        return 0;
    }
    auto& region = region_stack.back();
    const Reg limit = new_reg();
    const Reg valid = new_reg();
    emit(IRLoadConst{limit, region_size / static_cast<uint32_t>(size)});
    emit(IRBinary{IRBinaryOp::Lte, valid, count, limit, TypeKind::U64});
    check_region(valid, region.region_local);

    const Reg stride = new_reg();
    const Reg bytes = new_reg();
    emit(IRLoadConst{stride, size});
    emit(IRBinary{IRBinaryOp::Mul, bytes, count, stride, TypeKind::U64});
    const Reg ptr = new_reg();
    emit(IRRegionAlloc{ptr, bytes, region.region_local});
    if (!ctx.symbols.has_lifecycle(type)) return ptr;

    const Label begin = new_label();
    const Label done = new_label();
    emit(IRBranch{count, begin, done});
    emit(IRLabel{begin});
    const bool destroy = ctx.symbols.has_lifecycle(type, true);
    const Reg record = new_reg();
    if (destroy) {
        const Reg record_size = new_reg();
        emit(IRLoadConst{record_size, 32});
        emit(IRRegionAlloc{record, record_size, region.region_local});
    }
    emit_array_loop(ptr, count, type, false);
    if (destroy) {
        const Reg prev = new_reg();
        const Reg tag = new_reg();
        emit(IRLoadLocal{prev, region.head});
        auto it = std::find(region.arrays.begin(), region.arrays.end(), type);
        emit(IRLoadConst{tag, it - region.arrays.begin()});
        if (it == region.arrays.end()) region.arrays.push_back(type);
        emit(IRSetField{record, prev, 0});
        emit(IRSetField{record, tag, 8});
        emit(IRSetField{record, ptr, 16});
        emit(IRSetField{record, count, 24});
        emit(IRStoreLocal{region.head, record});
    }
    emit(IRLabel{done});
    return ptr;
}

void IRGenerator::emit_array_loop(Reg ptr, Reg count, const ast::Type* type, bool destroy) {
    const Local cursor = new_local();
    const Reg zero = new_reg();
    const Reg one = new_reg();
    const Reg size = new_reg();
    emit(IRLoadConst{zero, 0});
    emit(IRLoadConst{one, 1});
    emit(IRLoadConst{size, type_size(type, &ctx)});
    emit(IRStoreLocal{cursor, destroy ? count : zero});
    const Label test = new_label();
    const Label body = new_label();
    const Label done = new_label();
    emit(IRLabel{test});
    const Reg i = new_reg();
    const Reg more = new_reg();
    emit(IRLoadLocal{i, cursor});
    emit(IRBinary{IRBinaryOp::NotEq, more, i, destroy ? zero : count, TypeKind::U64});
    emit(IRBranch{more, body, done});
    emit(IRLabel{body});
    const Reg next = new_reg();
    const Reg offset = new_reg();
    const Reg elem = new_reg();
    emit(IRBinary{destroy ? IRBinaryOp::Sub : IRBinaryOp::Add, next, i, one, TypeKind::U64});
    emit(IRBinary{IRBinaryOp::Mul, offset, destroy ? next : i, size, TypeKind::U64});
    emit(IRBinary{IRBinaryOp::Add, elem, ptr, offset, TypeKind::U64});
    if (destroy) {
        emit_struct_dtor(elem, type);
    } else {
        const auto mark = dtor_stack.size();
        emit_struct_ctor(elem, type, true);
        finish_temporaries(mark);
    }
    emit(IRStoreLocal{cursor, next});
    emit(IRJump{test});
    emit(IRLabel{done});
}

void IRGenerator::drain_arrays(RegionInfo& region, Reg limit) {
    const Reg resume = new_reg();
    emit(IRLoadConst{resume, static_cast<int64_t>(region.exits.size())});
    emit(IRStoreLocal{region.resume, resume});
    emit(IRStoreLocal{region.limit, limit});
    emit(IRJump{region.cleanup});
    region.exits.push_back(new_label());
    emit(IRLabel{region.exits.back()});
}

void IRGenerator::emit_region_cleanup(const RegionInfo& region) {
    // A previous iteration may have reached sites below an early return.
    if (region.exits.empty()) return;
    const Label after = new_label();
    if (!current_terminated) emit(IRJump{after});
    emit(IRLabel{region.cleanup});
    if (!region.arrays.empty()) {
        const Label test = new_label();
        const Label body = new_label();
        const Label done = new_label();
        const Reg head = new_reg();
        emit(IRLabel{test});
        emit(IRLoadLocal{head, region.head});
        const Reg limit = new_reg();
        const Reg more = new_reg();
        emit(IRLoadLocal{limit, region.limit});
        emit(IRBinary{IRBinaryOp::NotEq, more, head, limit, TypeKind::U64});
        emit(IRBranch{more, body, done});
        emit(IRLabel{body});
        const Reg prev = new_reg();
        const Reg tag = new_reg();
        const Reg ptr = new_reg();
        const Reg count = new_reg();
        emit(IRGetField{prev, head, 0});
        emit(IRGetField{tag, head, 8});
        emit(IRGetField{ptr, head, 16});
        emit(IRGetField{count, head, 24});
        emit(IRStoreLocal{region.head, prev});
        for (size_t i = 0; i < region.arrays.size(); ++i) {
            const Reg id = new_reg();
            const Reg match = new_reg();
            const Label drop = new_label();
            const Label skip = new_label();
            emit(IRLoadConst{id, static_cast<int64_t>(i)});
            emit(IRBinary{IRBinaryOp::Eq, match, tag, id, TypeKind::U64});
            emit(IRBranch{match, drop, skip});
            emit(IRLabel{drop});
            emit_array_loop(ptr, count, region.arrays[i], true);
            emit(IRJump{test});
            emit(IRLabel{skip});
        }
        emit(IRJump{test});
        emit(IRLabel{done});
    }
    const Reg resume = new_reg();
    emit(IRLoadLocal{resume, region.resume});
    for (size_t i = 0; i + 1 < region.exits.size(); ++i) {
        const Reg id = new_reg();
        const Reg match = new_reg();
        const Label next = new_label();
        emit(IRLoadConst{id, static_cast<int64_t>(i)});
        emit(IRBinary{IRBinaryOp::Eq, match, resume, id, TypeKind::U64});
        emit(IRBranch{match, region.exits[i], next});
        emit(IRLabel{next});
    }
    emit(IRJump{region.exits.back()});
    if (!current_terminated) emit(IRLabel{after});
}

std::string IRGenerator::implicit_call_mangled(const ast::CallExpr& call) {
    if (!current_func || current_func->name.empty()) return {};
    auto fn_it = ctx.generic_call_mangles.find(current_func->name);
    if (fn_it == ctx.generic_call_mangles.end()) return {};
    auto call_it = fn_it->second.find(&call);
    if (call_it == fn_it->second.end()) return {};
    return call_it->second;
}

const ast::Type* IRGenerator::expr_static_type(const ast::Expr& expr) {
    return std::visit(overloaded{
        [&](const ast::VarExpr& v) -> const ast::Type* {
            for (int i = static_cast<int>(type_scopes.size()) - 1; i >= 0; --i) {
                auto it = type_scopes[i].find(v.name);
                if (it != type_scopes[i].end()) {
                    return canonicalize_ir_type(ctx, it->second);
                }
            }
            if (!current_method_struct_name.empty()) {
                auto field = resolve_struct_field_by_name(
                    ctx, current_method_struct_name, v.name);
                if (field.second) {
                    return canonicalize_ir_type(ctx, field.second);
                }
            }
            auto* sym = ctx.symbols.lookup(v.name);
            if (sym) {
                return canonicalize_ir_type(ctx, symbol_type(*sym));
            }
            return nullptr;
        },
        [&](const ast::FieldExpr& f) -> const ast::Type* {
            const ast::Type* base = expr_static_type(*f.base);
            if (!base) return nullptr;
            return canonicalize_ir_type(
                ctx, resolve_struct_field(ctx, base, f.field).second);
        },
        [&](const ast::IndexExpr& ix) -> const ast::Type* {
            const ast::Type* base = expr_static_type(*ix.base);
            while (base && base->kind == ast::TypeKind::Reference &&
                   base->pointed) {
                base = base->pointed;
            }
            if (base && base->kind == ast::TypeKind::Pointer && base->pointed) {
                return canonicalize_ir_type(ctx, base->pointed);
            }
            return nullptr;
        },
        [&](const ast::BinaryExpr& b) -> const ast::Type* {
            if (!current_type_subst || !expr.resolved_type || !is_numeric_kind(expr.resolved_type->kind))
                return expr.resolved_type;
            const auto* lhs = expr_static_type(*b.lhs);
            const auto* rhs = expr_static_type(*b.rhs);
            if (!lhs || !rhs) return expr.resolved_type;
            return ctx.types.get_builtin(binary_common_kind(lhs->kind, rhs->kind));
        },
        [&](const ast::ShiftExpr& shift) -> const ast::Type* {
            return expr_static_type(*shift.lhs);
        },
        [&](const ast::UnaryExpr& u) -> const ast::Type* {
            if (u.op == ast::UnaryOp::AddrOf) {
                const ast::Type* operand = expr_static_type(*u.operand);
                return operand ? ctx.types.get_pointer(operand) : nullptr;
            }
            return expr_static_type(*u.operand);
        },
        [&](const ast::CastExpr& c) -> const ast::Type* {
            const ast::Type* target = c.target;
            if (target && current_type_subst) {
                target = ctx.types.substitute_type(target, *current_type_subst);
            }
            return canonicalize_ir_type(ctx, target);
        },
        [&](const ast::CallExpr& c) -> const ast::Type* {
            if (c.callee) {
                if (const auto* mf = std::get_if<ast::FieldExpr>(&c.callee->kind)) {
                    const ast::Type* base = expr_static_type(*mf->base);
                    while (base &&
                           (base->kind == ast::TypeKind::Reference ||
                            base->kind == ast::TypeKind::Pointer) &&
                           base->pointed) {
                        base = base->pointed;
                    }
                    if (base && base->kind == ast::TypeKind::Struct) {
                        std::vector<std::string> path =
                            support::split_path(base->struct_name);
                        path.back() = path.back() + "::" + mf->field;
                        if (auto* sym = resolve_qualified(ctx, path)) {
                            if (const auto* ov = resolve_call_overload(c, *sym)) {
                                return canonicalize_ir_type(ctx, ov->return_type);
                            }
                        }
                    }
                    // Not a free-function path; do not run flatten_path here.
                    return expr.resolved_type;
                }

                // Type args may still be generic params, so rebuild the name.
                std::string mangled;
                if (!c.type_args.empty()) {
                    std::vector<const ast::Type*> args;
                    args.reserve(c.type_args.size());
                    for (const ast::Type* arg : c.type_args) {
                        const ast::Type* resolved = arg;
                        if (current_type_subst) {
                            resolved = ctx.types.substitute_type(
                                resolved, *current_type_subst);
                        }
                        args.push_back(resolved);
                    }
                    mangled = ctx.types.mangle_func_name(
                        support::join_namespace(support::flatten_path(c.callee)),
                        args);
                } else if (!c.resolved_mangled_name.empty()) {
                    mangled = implicit_call_mangled(c);
                    if (mangled.empty()) {
                        mangled = c.resolved_mangled_name;
                    }
                }
                if (!mangled.empty()) {
                    auto it = ctx.generic_return_types.find(mangled);
                    if (it != ctx.generic_return_types.end()) {
                        return canonicalize_ir_type(ctx, it->second);
                    }
                }

                if (auto* sym = resolve_qualified(
                        ctx, support::flatten_path(c.callee))) {
                    if (const auto* ov = resolve_call_overload(c, *sym)) {
                        return canonicalize_ir_type(ctx, ov->return_type);
                    }
                }
            }
            return expr.resolved_type;
        },
        [&](const ast::SizeofExpr&) -> const ast::Type* {
            return ctx.types.get_builtin(ast::TypeKind::U64);
        },
        [&](const ast::StructInitExpr& s) -> const ast::Type* {
            const ast::Type* t = struct_init_type(s);
            return t ? t : expr.resolved_type;
        },
        [&](const auto&) -> const ast::Type* {
            return expr.resolved_type;
        }
    }, expr.kind);
}

const ast::Type* IRGenerator::struct_init_type(const ast::StructInitExpr& node) {
    auto resolve_args = [&]() {
        std::vector<const ast::Type*> args;
        args.reserve(node.type_args.size());
        for (const ast::Type* arg : node.type_args) {
            const ast::Type* resolved = arg;
            if (current_type_subst) {
                resolved = ctx.types.substitute_type(resolved, *current_type_subst);
            }
            args.push_back(canonicalize_ir_type(ctx, resolved));
        }
        return args;
    };

    const ast::Type* struct_type = nullptr;
    if (node.type_ref) {
        if (const auto* var = std::get_if<ast::VarExpr>(&node.type_ref->kind)) {
            if (!node.type_args.empty()) {
                struct_type = ctx.types.get_generic_instantiation(
                    var->name, resolve_args());
            }
            if (!struct_type) {
                struct_type = ctx.types.get_struct(var->name);
            }
        } else if (const auto* ns = std::get_if<ast::NamespaceExpr>(&node.type_ref->kind)) {
            auto expr = ast::Expr{*ns, node.type_ref->loc};
            const std::string full_name =
                support::join_namespace(support::flatten_path(&expr));
            if (!node.type_args.empty()) {
                struct_type = ctx.types.get_generic_instantiation(
                    full_name, resolve_args());
            }
            if (!struct_type) {
                struct_type = ctx.types.get_struct(full_name);
            }
        } else if (const auto* te = std::get_if<ast::TypeExpr>(&node.type_ref->kind)) {
            struct_type = te->type;
            if (struct_type && current_type_subst) {
                struct_type = ctx.types.substitute_type(
                    struct_type, *current_type_subst);
            }
        }
    }

    if (!struct_type || struct_type->kind != ast::TypeKind::Struct) {
        return nullptr;
    }

    for (const ast::Type* arg : struct_type->type_args) {
        if (arg && arg->kind == ast::TypeKind::Generic) {
            return nullptr;
        }
    }

    struct_type = canonicalize_ir_type(ctx, struct_type);
    if (!struct_type || struct_type->kind != ast::TypeKind::Struct) {
        return nullptr;
    }

    if (!lookup_struct(ctx, struct_type->struct_name) &&
        !struct_type->type_args.empty()) {
        if (ctx.types.try_instantiate(struct_type->struct_name,
                                      struct_type->type_args)) {
            const auto* fields =
                ctx.types.get_struct_fields(struct_type->struct_name);
            if (fields) {
                const auto* field_attrs =
                    ctx.types.get_struct_field_attrs(struct_type->struct_name);
                ctx.symbols.declare_struct_global(
                    struct_type->struct_name, *fields, {},
                    field_attrs ? *field_attrs
                                : std::vector<std::vector<ast::Attribute>>{});
            }
        }
    }

    return struct_type;
}

Reg IRGenerator::gen_expr(const ast::Expr& expr) {
    const Reg value = gen_raw_expr(expr);
    if (std::holds_alternative<ast::StructInitExpr>(expr.kind) ||
        std::holds_alternative<ast::CallExpr>(expr.kind)) {
        const auto* type = expr_static_type(expr);
        if (ctx.symbols.has_lifecycle(type, true)) {
            const Local temp = new_local();
            emit(IRStoreLocal{temp, value});
            register_struct_dtor(temp, type);
        }
    }
    return value;
}

Reg IRGenerator::gen_raw_expr(const ast::Expr& expr) {
    ErrorLocationScope location_scope(ctx.errors, expr.loc);

    auto lookup_local = [&](const std::string& name, uint32_t& local_out, const ast::Type*& type_out) -> bool {
        for (int i = static_cast<int>(local_scopes.size()) - 1; i >= 0; --i) {
            auto it = local_scopes[i].find(name);
            if (it != local_scopes[i].end()) {
                local_out = it->second;
                auto tit = type_scopes[i].find(name);
                if (tit != type_scopes[i].end()) {
                    type_out = tit->second;
                } else {
                    type_out = nullptr;
                }
                return true;
            }
        }
        return false;
    };

    auto resolve_function_id = [&](const std::vector<std::string>& path) -> uint32_t {
        const std::string qname = support::join_namespace(path);
        auto it = function_ids.find(qname);
        if (it != function_ids.end()) {
            return it->second;
        }


        if (current_module || !generic_module_ns.empty()) {
            const std::vector<std::string>& mod_path = generic_module_ns.empty()
                ? current_module->namespace_path : generic_module_ns;
            {
                const std::string qualified = support::qualify_name(
                    mod_path,
                    namespace_stack,
                    support::join_namespace(path)
                );
                auto it2 = function_ids.find(qualified);
                if (it2 != function_ids.end()) {
                    return it2->second;
                }
            }
            {
                std::vector<std::string> full = mod_path;
                full.insert(full.end(), path.begin(), path.end());
                const std::string qualified = support::join_namespace(full);
                auto it2 = function_ids.find(qualified);
                if (it2 != function_ids.end()) {
                    return it2->second;
                }
            }
            if (path.size() == 1) {
                const std::string qualified = support::qualify_name(
                    mod_path,
                    namespace_stack,
                    path[0]
                );
                auto it2 = function_ids.find(qualified);
                if (it2 != function_ids.end()) {
                    return it2->second;
                }
            }
        }

        // Last resort: check if the symbol was imported via `using`
        if (auto* sym = resolve_qualified(ctx, path)) {
            if (std::get_if<quant::symb_t::FuncSymbol>(&sym->data)) {
                std::vector<std::string> full = sym->owning_module;
                full.insert(full.end(), path.begin(), path.end());
                const std::string qualified = support::join_namespace(full);
                auto it3 = function_ids.find(qualified);
                if (it3 != function_ids.end()) {
                    return it3->second;
                }
            }
        }

        ctx.errors.add("Undefined function: " + qname);
        return 0;
    };

    return std::visit(overloaded{
        [&](const ast::IntExpr& node) -> uint32_t {
            const uint32_t dst = new_reg();
            emit(IRLoadConst{ dst, node.value });
            return dst;
        },

        [&](const ast::BoolExpr& node) -> uint32_t {
            const uint32_t dst = new_reg();
            emit(IRLoadConst{ dst, node.value ? 1 : 0 });
            return dst;
        },

        [&](const ast::NullPtrExpr&) -> uint32_t {
            const uint32_t dst = new_reg();
            emit(IRLoadConst{ dst, 0 });
            return dst;
        },

        [&](const ast::FloatExpr& node) -> uint32_t {
            const uint32_t dst = new_reg();
            ast::TypeKind kind = ast::TypeKind::F64;
            if (expr.resolved_type && expr.resolved_type->kind == ast::TypeKind::F32) {
                kind = ast::TypeKind::F32;
            }
            emit(IRLoadFloatConst{ dst, node.value, kind });
            return dst;
        },

        [&](const ast::StringExpr& node) -> uint32_t {
            const Reg dst = new_reg();

            uint32_t id = program.strings.size();

            program.strings.push_back(IRString{
                id,
                node.value
            });

            emit(IRLoadString{ dst, id });

            return dst;
        },

        [&](const ast::CharExpr& node) -> uint32_t {
            const uint32_t dst = new_reg();
            emit(IRLoadConst{ dst, node.value });
            return dst;
        },

        [&](const ast::VarExpr& node) -> uint32_t {
            uint32_t local = 0;
            const ast::Type* type = nullptr;

            if (lookup_local(node.name, local, type)) {
                check_live(local, node.name);
                const uint32_t dst = new_reg();
                emit(IRLoadLocal{ dst, local });
                return dst;
            }

            // Bare field read inside a method: <this>.<field>.
            if (!current_method_struct_name.empty()) {
                const auto field = resolve_struct_field_by_name(ctx, current_method_struct_name, node.name);
                if (field.second) {
                    uint32_t self_local = 0;
                    const ast::Type* self_type = nullptr;
                    if (lookup_local("this", self_local, self_type)) {
                        const uint32_t self_ptr = new_reg();
                        emit(IRLoadLocal{ self_ptr, self_local });

                        // Struct-typed fields are stored inline. Return their
                        // address so method calls / nested access operate on
                        // the embedded object instead of loading its first
                        // qword as a pointer.
                        if (field.second->kind == ast::TypeKind::Struct) {
                            const uint32_t off = new_reg();
                            emit(IRLoadConst{ off, static_cast<int64_t>(field.first) });
                            const uint32_t dst = new_reg();
                            emit(IRBinary{ IRBinaryOp::Add, dst, self_ptr, off, ast::TypeKind::U64 });
                            return dst;
                        }

                        const uint32_t dst = new_reg();
                        emit(IRGetField{ dst, self_ptr, field.first });
                        return dst;
                    }
                }
            }

            auto* sym = ctx.symbols.lookup(node.name);
            if (!sym) {
                ctx.errors.add("Undefined variable: " + node.name); return 0;
            }

            if (!symbol_type(*sym)) {
                ctx.errors.add("Symbol is not a value: " + node.name); return 0;
            }

            if (auto* vs = std::get_if<symb_t::VarSymbol>(&sym->data)) {
                if (!vs->is_mut && vs->const_value.has_value()) {
                    const uint32_t dst = new_reg();
                    emit(IRLoadConst{ dst, static_cast<int32_t>(*vs->const_value) });
                    return dst;
                }

                const std::string qname = support::qualify_name(
                    sym->owning_module, {}, node.name
                );
                auto git = global_ids.find(qname);
                if (git != global_ids.end()) {
                    const uint32_t dst = new_reg();
                    if (vs->type && vs->type->kind == ast::TypeKind::Struct) {
                        emit(IRLoadGlobalAddr{ dst, git->second });
                    } else {
                        emit(IRLoadGlobal{ dst, git->second });
                    }
                    return dst;
                }
            }

            ctx.errors.add("Global value lowering is not implemented yet: " + node.name); return 0;
        },

        [&](const ast::BinaryExpr& node) -> uint32_t {
            auto operand_kind = [&](const ast::Expr* expr, ast::TypeKind fallback) {
                const ast::Type* type = expr ? expr_static_type(*expr) : nullptr;
                if (!type && expr) {
                    type = expr->resolved_type;
                }
                if (!type) {
                    return fallback;
                }
                const ast::TypeKind kind = type->kind;

                // Enums use i32 as their runtime representation.
                return kind == ast::TypeKind::Enum ? ast::TypeKind::I32 : kind;
            };

            const ast::TypeKind lhs_kind = operand_kind(node.lhs, ast::TypeKind::I32);
            const ast::TypeKind rhs_kind = operand_kind(node.rhs, lhs_kind);
            const ast::TypeKind common = binary_common_kind(lhs_kind, rhs_kind);

            // Widen each operand to the common type before the operation.
            // nullptr is a pointer-sized zero, so it needs no cast (the
            // comparison just works as a plain 8-byte compare).
            auto widen_operand = [&](const ast::Expr* op, ast::TypeKind k) -> uint32_t {
                const uint32_t reg = gen_expr(*op);
                if (k == common || k == ast::TypeKind::NullPtr) return reg;
                const uint32_t c = new_reg();
                emit(IRCast{ c, reg, k, common, ast::CastKind::ValueCast });
                return c;
            };

            const uint32_t lhs = widen_operand(node.lhs, lhs_kind);
            const uint32_t rhs = widen_operand(node.rhs, rhs_kind);
            const uint32_t dst = new_reg();

            emit(IRBinary{
                map_op(node.op),
                dst,
                lhs,
                rhs,
                common
            });

            return dst;
        },

        [&](const ast::UnaryExpr& node) -> uint32_t {
            // Address-of: &expr
            if (node.op == ast::UnaryOp::AddrOf) {
                // Handle &var (local variable)
                if (const auto* var = std::get_if<ast::VarExpr>(&node.operand->kind)) {
                    const ast::Type* var_type = nullptr;
                    for (int i = static_cast<int>(type_scopes.size()) - 1; i >= 0; --i) {
                        auto tit = type_scopes[i].find(var->name);
                        if (tit != type_scopes[i].end()) {
                            var_type = tit->second;
                            break;
                        }
                    }
                    for (int i = static_cast<int>(local_scopes.size()) - 1; i >= 0; --i) {
                        auto it = local_scopes[i].find(var->name);
                        if (it != local_scopes[i].end()) {
                            const uint32_t local = it->second;
                            check_live(local, var->name);
                            const uint32_t dst = new_reg();
                            // Struct locals store a pointer via IRAlloca — the local IS the pointer
                            if (var_type && var_type->kind == ast::TypeKind::Struct) {
                                emit(IRLoadLocal{ dst, local });
                            } else {
                                emit(IRAddrOf{ dst, local });
                            }
                            return dst;
                        }
                    }

                    // Global variable address
                    auto* gsym = ctx.symbols.lookup(var->name);
                    if (gsym) {
                        if (auto* gvs = std::get_if<symb_t::VarSymbol>(&gsym->data)) {
                            if (gvs->is_mut || !gvs->const_value.has_value()) {
                                const std::string qname = support::qualify_name(
                                    gsym->owning_module, {}, var->name
                                );
                                auto git = global_ids.find(qname);
                                if (git != global_ids.end()) {
                                    const uint32_t dst = new_reg();
                                    emit(IRLoadGlobalAddr{ dst, git->second });
                                    return dst;
                                }
                            }
                        }
                    }
                }
                ctx.errors.add("Cannot take address of non-local expression");
                return 0;
            }

            const uint32_t operand = gen_expr(*node.operand);
            const uint32_t dst = new_reg();
            const uint32_t zero = new_reg();
            emit(IRLoadConst{ zero, 0 });

            ast::TypeKind tk = ast::TypeKind::I32;
            const ast::Type* operand_type =
                node.operand ? expr_static_type(*node.operand) : nullptr;
            if (!operand_type && node.operand) {
                operand_type = node.operand->resolved_type;
            }
            if (operand_type) {
                tk = operand_type->kind;
            }

            if (node.op == ast::UnaryOp::Neg) {
                emit(IRBinary{ IRBinaryOp::Sub, dst, zero, operand, tk });
            } else {
                emit(IRBinary{ IRBinaryOp::Eq, dst, operand, zero, tk });
            }

            return dst;
        },

        [&](const ast::AssignExpr& node) -> uint32_t {
            if (!node.target || !node.value) {
                ctx.errors.add("Assignment target or value is missing"); return 0;
            }

            const auto* root = node.target;
            while (const auto* field = std::get_if<ast::FieldExpr>(&root->kind)) root = field->base;
            if (auto* e = owner(*root); e && e->borrow == Borrow::None)
                e->borrow = Borrow::Expression;
            const auto* target = expr_static_type(*node.target);
            if (!target) target = node.target->resolved_type;
            if (target && target->kind == TypeKind::Struct) {
                const Reg dst = gen_expr(*node.target);
                const Reg src = gen_expr_as(*node.value, target);
                if (ctx.symbols.has_lifecycle(target, true)) emit_struct_dtor(dst, target);
                copy_struct(dst, src, target);
                return dst;
            }

            if (const auto* var = std::get_if<ast::VarExpr>(&node.target->kind)) {
                for (int i = static_cast<int>(local_scopes.size()) - 1; i >= 0; --i) {
                    auto it = local_scopes[i].find(var->name);
                    if (it != local_scopes[i].end()) {
                        const uint32_t local = it->second;
                        const ast::Type* var_type = nullptr;
                        auto tit = type_scopes[i].find(var->name);
                        if (tit != type_scopes[i].end()) var_type = tit->second;
                        const uint32_t v = gen_expr_as(*node.value, var_type);
                        emit(IRStoreLocal{ local, v });
                        return v;
                    }
                }

                // Bare field write inside a method: <this>.<field> = value.
                if (!current_method_struct_name.empty()) {
                    const auto field = resolve_struct_field_by_name(ctx, current_method_struct_name, var->name);
                    if (field.second) {
                        uint32_t self_local = 0;
                        const ast::Type* self_type = nullptr;
                        if (lookup_local("this", self_local, self_type)) {
                            const uint32_t self_ptr = new_reg();
                            emit(IRLoadLocal{ self_ptr, self_local });

                            const uint32_t v = gen_expr_as(*node.value, field.second);
                            emit(IRSetField{ self_ptr, v, field.first });
                            return v;
                        }
                    }
                }

                auto* sym = ctx.symbols.lookup(var->name);
                if (!sym) {
                    ctx.errors.add("Undefined variable: " + var->name); return 0;
                }

                if (!symbol_is_mutable(*sym)) {
                    ctx.errors.add("Cannot assign to immutable variable: " + var->name); return 0;
                }

                const std::string qname = support::qualify_name(
                    sym->owning_module, {}, var->name
                );
                auto git = global_ids.find(qname);
                if (git != global_ids.end()) {
                    const ast::Type* type = canonicalize_ir_type(ctx, symbol_type(*sym));
                    const uint32_t v = gen_expr_as(*node.value, type);
                    emit(IRStoreGlobal{git->second, v});
                    return v;
                }

                ctx.errors.add("Global assignment lowering is not implemented yet: " + var->name); return 0;
            }

            if (const auto* field = std::get_if<ast::FieldExpr>(&node.target->kind)) {
                const uint32_t base = gen_expr(*field->base);
                // Use the current instantiation type, not the one in the shared AST.
                const ast::Type* base_type = expr_static_type(*field->base);
                if (!base_type) {
                    base_type = field->base->resolved_type;
                }

                const auto [offset, field_type] = resolve_struct_field(ctx, base_type, field->field);

                const uint32_t v = gen_expr_as(*node.value, field_type);

                emit(IRSetField{
                    base,
                    v,
                    offset
                });

                return v;
            }

            if (const auto* index = std::get_if<ast::IndexExpr>(&node.target->kind)) {
                const uint32_t base = gen_expr(*index->base);
                const uint32_t idx = gen_expr(*index->index);

                const ast::Type* base_type = expr_static_type(*index->base);
                if (!base_type) {
                    base_type = index->base->resolved_type;
                }
                // Auto-deref references
                if (base_type && base_type->kind == ast::TypeKind::Reference && base_type->pointed) {
                    base_type = base_type->pointed;
                }
                if (!base_type || base_type->kind != ast::TypeKind::Pointer || !base_type->pointed) {
                    ctx.errors.add("Invalid pointer index in assignment"); return 0;
                }

                const ast::Type* elem_type = base_type->pointed;
                uint32_t elem_size = type_size(elem_type, &ctx);
                const uint32_t v = gen_expr_as(*node.value, elem_type);

                emit(IRStoreElement{base, idx, v, elem_size});
                return v;
            }

            ctx.errors.add("Assignment target must be variable, field access, or index expression"); return 0;
        },

        [&](const ast::FieldExpr& node) -> uint32_t {
            const uint32_t base = gen_expr(*node.base);
            // `resolved_type` can belong to another instantiation here.
            const ast::Type* base_type = expr_static_type(*node.base);
            if (!base_type) {
                base_type = node.base->resolved_type;
            }

            const auto [offset, field_type] = resolve_struct_field(ctx, base_type, node.field);

            // Struct-typed fields are stored inline at their cumulative byte offset;
            // return the address of the sub-object so chained field access /
            // method calls keep working on the embedded data.
            if (field_type && field_type->kind == ast::TypeKind::Struct) {
                const uint32_t off = new_reg();
                emit(IRLoadConst{ off, static_cast<int64_t>(offset) });
                const uint32_t dst = new_reg();
                emit(IRBinary{ IRBinaryOp::Add, dst, base, off, ast::TypeKind::U64 });
                return dst;
            }

            const uint32_t dst = new_reg();
            emit(IRGetField{
                dst,
                base,
                offset
            });

            return dst;
        },

        [&](const ast::CallExpr& node) -> uint32_t {
            auto recorded_overload = [&]() -> std::string {
                std::string name = node.resolved_overload_name;
                if (current_func) {
                    auto it = ctx.overload_call_names.find(current_func->name);
                    if (it != ctx.overload_call_names.end()) {
                        auto jt = it->second.find(&node);
                        if (jt != it->second.end()) name = jt->second;
                    }
                }
                return name;
            };

            // Lower a method call: resolve <struct>::<method>, pass the receiver
            // (the struct's address) as the first argument, honor sret, and
            // coerce the user arguments to the declared parameter types.
            auto emit_method_call = [&](const std::string& struct_name,
                                        const std::string& method_name,
                                        uint32_t self_reg,
                                        bool have_self) -> uint32_t {
                std::vector<std::string> method_path = support::split_path(struct_name);
                method_path.back() = method_path.back() + "::" + method_name;

                // Method symbols are keyed as "<struct>::<method>" in the
                // enclosing namespace; the full path is only an IR name.
                symb_t::Symbol* fn_sym = nullptr;
                if (method_path.size() >= 2) {
                    fn_sym = resolve_qualified(ctx, {
                        method_path[method_path.size() - 2] + "::" + method_name
                    });
                }
                if (!fn_sym) fn_sym = resolve_qualified(ctx, method_path);
                const auto* ov = fn_sym ? resolve_call_overload(node, *fn_sym) : nullptr;
                const std::string overload_name = recorded_overload();
                const uint32_t func_id = !overload_name.empty()
                    ? resolve_function_name(overload_name)
                    : resolve_function_id(method_path);

                std::vector<uint32_t> args;
                args.reserve(node.args.size() + 2);
                if (have_self) {
                    args.push_back(self_reg);
                }

                bool is_sret_call = false;
                uint32_t sret_ptr = 0;
                {
                    const ast::Type* ret_type = ov ? ov->return_type : nullptr;
                    if (ret_type && ret_type->kind == ast::TypeKind::Struct) {
                        is_sret_call = true;
                        int sz = type_size(ret_type, &ctx);
                        if (current_func) current_func->extra_stack += sz;
                        sret_ptr = new_reg();
                        emit(IRAlloca{ sret_ptr, static_cast<uint32_t>(current_func ? current_func->extra_stack : 0) });
                        args.push_back(sret_ptr);
                    }
                }

                for (size_t i = 0; i < node.args.size(); ++i) {
                    const auto* arg = node.args[i];
                    if (!arg) {
                        ctx.errors.add("Null call argument"); return 0;
                    }
                    const ast::Type* param_type = nullptr;
                    if (ov && i < ov->arg_types.size()) param_type = ov->arg_types[i];
                    args.push_back(gen_expr_as(*arg, param_type, true));
                }

                const uint32_t dst = new_reg();
                emit(IRCall{ dst, func_id, args, is_sret_call });
                return is_sret_call ? sret_ptr : dst;
            };

            // Method call: <struct expr>.<method>(args).
            if (node.callee) {
                if (const auto* mf = std::get_if<ast::FieldExpr>(&node.callee->kind)) {
                    const ast::Type* base_type = mf->base ? expr_static_type(*mf->base) : nullptr;
                    if (!base_type && mf->base) {
                        base_type = mf->base->resolved_type;
                    }
                    if (base_type) {
                        if (base_type->kind == ast::TypeKind::Reference && base_type->pointed) {
                            base_type = base_type->pointed;
                        }
                        if (base_type->kind == ast::TypeKind::Pointer && base_type->pointed) {
                            base_type = base_type->pointed;
                        }
                    }

                    if (!base_type || base_type->kind != ast::TypeKind::Struct) {
                        ctx.errors.add("Method call on non-struct type: " + mf->field); return 0;
                    }

                    if (auto* e = owner(*mf->base); e && e->borrow == Borrow::None)
                        e->borrow = Borrow::Expression;
                    const uint32_t self_reg = gen_expr(*mf->base);
                    return emit_method_call(base_type->struct_name, mf->field, self_reg, true);
                }
            }

            if (!region_stack.empty() && node.callee) {
                auto callee_path = support::flatten_path(node.callee);
                if (callee_path.size() == 1 && callee_path[0] == "alloc") {
                    if (node.args.size() == 2) {
                        // alloc(T, count) — typed allocation
                        const auto* type_expr = std::get_if<ast::TypeExpr>(&node.args[0]->kind);
                        if (!type_expr || !type_expr->type) {
                            ctx.errors.add("First argument to alloc must be a type, e.g. alloc(i32, 10)"); return 0;
                        }
                        const auto* type = type_expr->type;
                        if (current_type_subst) type = ctx.types.substitute_type(type, *current_type_subst);
                        return gen_typed_alloc(canonicalize_ir_type(ctx, type), gen_expr(*node.args[1]));
                    }

                    if (node.args.size() != 1 || !node.args[0]) {
                        ctx.errors.add("alloc takes 1 argument (bytes) or 2 arguments (type, count)"); return 0;
                    }
                    return gen_typed_alloc(ctx.types.get_builtin(TypeKind::U8), gen_expr(*node.args[0]));
                }
            }

            if (!node.callee) {
                ctx.errors.add("Call callee is missing"); return 0;
            }

            const auto callee_path = support::flatten_path(node.callee);

            // A bare call inside a method body with no matching free function
            // is a call to a sibling method of the current struct (implicit
            // receiver). Mirrors the semantic pass.
            if (!current_method_struct_name.empty()
                    && node.type_args.empty()
                    && node.resolved_mangled_name.empty()
                    && callee_path.size() == 1) {
                const auto* existing = resolve_qualified(ctx, callee_path);
                const bool is_free_func = existing
                    && std::get_if<quant::symb_t::FuncSymbol>(&existing->data);
                if (!is_free_func
                        && struct_has_method(ctx, current_method_struct_name, callee_path[0])) {
                    uint32_t self_local = 0;
                    const ast::Type* self_type = nullptr;
                    if (lookup_local("this", self_local, self_type)) {
                        const uint32_t self_ptr = new_reg();
                        emit(IRLoadLocal{ self_ptr, self_local });
                        return emit_method_call(current_method_struct_name, callee_path[0], self_ptr, true);
                    }
                }
            }

            // Handle generic function calls: use mangled name. The mangling
            // must include the full module path to match the semantic pass's
            // instantiation name (e.g. "gm::g<i32>" -> "gm::g$4").
            std::string mangled;
            if (!node.type_args.empty()) {
                std::vector<const ast::Type*> resolved_type_args;
                for (const auto* arg : node.type_args) {
                    const ast::Type* a = arg;
                    if (current_type_subst) {
                        a = ctx.types.substitute_type(a, *current_type_subst);
                    }
                    resolved_type_args.push_back(a);
                }
                mangled = ctx.types.mangle_func_name(support::join_namespace(callee_path), resolved_type_args);
            } else if (!node.resolved_mangled_name.empty()) {
                // Implicit generic call. The shared node keeps the last
                // instantiation name, so prefer the record for this function.
                mangled = implicit_call_mangled(node);
                if (mangled.empty()) {
                    mangled = node.resolved_mangled_name;
                }
            }
            const bool is_generic_call = !node.type_args.empty() || !node.resolved_mangled_name.empty();

            auto* fn_sym = resolve_qualified(ctx, callee_path);
            const auto* ov = fn_sym ? resolve_call_overload(node, *fn_sym) : nullptr;
            const std::string overload_name = recorded_overload();

            std::vector<uint32_t> args;
            args.reserve(node.args.size());

            for (size_t i = 0; i < node.args.size(); ++i) {
                const auto* arg = node.args[i];
                if (!arg) {
                    ctx.errors.add("Null call argument"); return 0;
                }
                const ast::Type* param_type = nullptr;
                if (is_generic_call) {
                    auto it = ctx.generic_arg_types.find(mangled);
                    if (it != ctx.generic_arg_types.end() && i < it->second.size()) {
                        param_type = it->second[i];
                    }
                } else if (ov && i < ov->arg_types.size()) {
                    param_type = ov->arg_types[i];
                }
                args.push_back(gen_expr_as(*arg, param_type, true));
            }

            uint32_t func_id = 0;

            if (is_generic_call) {
                func_id = resolve_function_id({mangled});
            } else if (!overload_name.empty()) {
                func_id = resolve_function_name(overload_name);
            } else {
                func_id = resolve_function_id(callee_path);
            }

            // Check if callee returns a struct (needs sret). Generic calls
            // have no symbol under the un-mangled name; use the concrete
            // (mangled) instantiation return type recorded by the semantic pass.
            bool is_sret_call = false;
            uint32_t sret_ptr = 0;
            {
                const ast::Type* ret_type = nullptr;
                if (is_generic_call) {
                    auto it = ctx.generic_return_types.find(mangled);
                    if (it != ctx.generic_return_types.end()) ret_type = it->second;
                } else if (ov) {
                    ret_type = ov->return_type;
                }
                if (ret_type && ret_type->kind == ast::TypeKind::Struct) {
                        is_sret_call = true;
                        int sz = type_size(ret_type, &ctx);
                        if (current_func) current_func->extra_stack += sz;
                        sret_ptr = new_reg();
                        emit(IRAlloca{ sret_ptr, static_cast<uint32_t>(current_func ? current_func->extra_stack : 0) });
                        args.insert(args.begin(), sret_ptr);
                    }
            }

            const uint32_t dst = new_reg();
            emit(IRCall{
                dst,
                func_id,
                args,
                is_sret_call
            });

            if (is_sret_call) {
                return sret_ptr;
            }
            return dst;
        },

        [&](const ast::NamespaceExpr& node) -> uint32_t {
            auto tmp = ast::Expr{ node };
            auto path = support::flatten_path(&tmp);
            auto* sym = resolve_qualified(ctx, path);
            if (sym) {
                if (auto* vs = std::get_if<symb_t::VarSymbol>(&sym->data)) {
                    if (vs->const_value.has_value()) {
                        const uint32_t dst = new_reg();
                        emit(IRLoadConst{ dst, static_cast<int32_t>(*vs->const_value) });
                        return dst;
                    }
                }
            }
            ctx.errors.add("Namespace expressions are not supported in IR generation yet"); return 0;
        },

        [&](const ast::CastExpr& node) -> uint32_t {
            const uint32_t src = gen_expr(*node.value);
            const uint32_t dst = new_reg();

            ast::TypeKind src_kind = ast::TypeKind::Void;
            const ast::Type* value_type = expr_static_type(*node.value);
            if (!value_type) {
                value_type = node.value->resolved_type;
            }
            if (value_type) {
                src_kind = value_type->kind;
            }

            // A value cast to str is a number-to-string conversion: semantic
            // analysis rejects every other cast to a pointer, so the target
            // being *char with a numeric source is exactly `number as str`.
            ast::CastKind kind = node.kind;
            if (kind == ast::CastKind::ValueCast &&
                is_str_type(node.target) &&
                is_numeric_kind(src_kind)) {
                kind = ast::CastKind::Format;
            }

            emit(IRCast{
                dst,
                src,
                src_kind,
                node.target->kind,
                kind
            });
            return dst;
        },

        [&](const ast::StructInitExpr& node) -> uint32_t {
            // Resolve raw type args (e.g. `T`) for this instantiation.
            const bool implicit_init =
                node.type_ref &&
                std::holds_alternative<ast::TypeExpr>(node.type_ref->kind);
            const ast::Type* struct_type =
                (implicit_init && struct_init_expected)
                    ? struct_init_expected
                    : struct_init_type(node);
            if (!struct_type) {
                struct_type = expr.resolved_type;
            }
            if (!struct_type || struct_type->kind != ast::TypeKind::Struct) {
                ctx.errors.add("StructInitExpr: invalid or missing struct type"); return 0;
            }

            int sz = type_size(struct_type, &ctx);
            if (sz <= 0) {
                ctx.errors.add("StructInitExpr: zero-size struct"); return 0;
            }

            // Allocate stack space for the struct
            if (current_func) current_func->extra_stack += sz;
            const uint32_t ptr = new_reg();
            emit(IRAlloca{ ptr, static_cast<uint32_t>(current_func ? current_func->extra_stack : 0) });

            if (node.args.empty()) {
                emit_struct_ctor(ptr, struct_type, false);
                return ptr;
            }

            const auto* ss = ctx.symbols.struct_info(struct_type);
            if (!ss || ss->field_types.size() != node.args.size()) {
                ctx.errors.add("Invalid struct layout: " + struct_type->struct_name);
                return 0;
            }
            for (size_t i = 0; i < node.args.size(); ++i) {
                const auto* field = ss->field_types[i];
                const Reg value = gen_expr_as(*node.args[i], field);
                const uint32_t offset = struct_base_offset(ss, i, ctx);
                if (field->kind == TypeKind::Struct) copy_struct(field_address(ptr, offset), value, field);
                else emit(IRSetField{ptr, value, offset});
            }
            emit_struct_hook(ptr, struct_type, false);
            return ptr;
        },

        [&](const ast::SizeofExpr& node) -> uint32_t {
            // `sizeof(T)` still holds the parameter in the shared body.
            const ast::Type* type = node.type;
            if (current_type_subst) {
                type = ctx.types.substitute_type(type, *current_type_subst);
            }
            if (type->kind == TypeKind::Struct && !type->type_args.empty()) {
                ctx.types.try_instantiate(type->struct_name, type->type_args);
            }
            int sz = ctx.types.type_size(type);
            if (sz <= 0) {
                ctx.errors.add("sizeof: zero or unknown size"); return 0;
            }
            const uint32_t dst = new_reg();
            emit(IRLoadConst{ dst, static_cast<int64_t>(sz) });
            return dst;
        },

        [&](const ast::TypeExpr&) -> uint32_t {
            ctx.errors.add("Type used as value in IR generation"); return 0;
        },

        [&](const ast::IndexExpr& node) -> uint32_t {
            const uint32_t base = gen_expr(*node.base);
            const uint32_t idx = gen_expr(*node.index);
            const uint32_t dst = new_reg();

            const ast::Type* base_type = expr_static_type(*node.base);
            if (!base_type) {
                base_type = node.base->resolved_type;
            }
            // Auto-deref references
            if (base_type && base_type->kind == ast::TypeKind::Reference && base_type->pointed) {
                base_type = base_type->pointed;
            }
            if (!base_type || base_type->kind != ast::TypeKind::Pointer || !base_type->pointed) {
                ctx.errors.add("Invalid pointer index in IR gen"); return 0;
            }

            const ast::Type* elem_type = base_type->pointed;
            uint32_t elem_size = type_size(elem_type, &ctx);

            if (elem_type && elem_type->kind == ast::TypeKind::Struct) {
                const uint32_t sz = new_reg();
                emit(IRLoadConst{sz, static_cast<int64_t>(elem_size)});
                const uint32_t scaled = new_reg();
                emit(IRBinary{IRBinaryOp::Mul, scaled, idx, sz, ast::TypeKind::U64});
                const uint32_t addr = new_reg();
                emit(IRBinary{IRBinaryOp::Add, addr, base, scaled, ast::TypeKind::U64});
                return addr;
            }

            emit(IRLoadElement{dst, base, idx, elem_size});
            return dst;
        },
        [&](const ast::ShiftExpr& node) -> uint32_t {
            const uint32_t lhs = gen_expr(*node.lhs);
            const uint32_t rhs = gen_expr(*node.rhs);
            const uint32_t dst = new_reg();

            const ast::Type* lhs_ty = expr_static_type(*node.lhs);
            if (!lhs_ty) {
                lhs_ty = node.lhs->resolved_type;
            }
            const bool is_signed_lhs = lhs_ty &&
                (is_signed_int_kind(lhs_ty->kind) || lhs_ty->kind == ast::TypeKind::Enum);
            const bool is_ar = !node.is_left && is_signed_lhs;

            emit(IRShift{dst, lhs, rhs, node.is_left, is_ar});
            return dst;
        }
    }, expr.kind);
}

Reg IRGenerator::gen_expr_as(const ast::Expr& expr, const ast::Type* target, bool argument) {
    if (const auto* u = std::get_if<ast::UnaryExpr>(&expr.kind); u && u->op == ast::UnaryOp::AddrOf) {
        auto* e = owner(*u->operand);
        if (e && e->borrow != Borrow::Stored)
            e->borrow = argument ? Borrow::Expression : Borrow::Stored;
    }
    const ast::Type* saved_expected = struct_init_expected;
    if (target && target->kind == ast::TypeKind::Struct) {
        if (const auto* si = std::get_if<ast::StructInitExpr>(&expr.kind)) {
            if (si->type_ref &&
                std::holds_alternative<ast::TypeExpr>(si->type_ref->kind)) {
                struct_init_expected = target;
            }
        }
    }

    const bool owning = ctx.symbols.has_lifecycle(target, true);
    const Reg v = owning ? gen_raw_expr(expr) : gen_expr(expr);
    struct_init_expected = saved_expected;
    if (owning) transfer(expr);
    if (!target) return v;

    const ast::Type* src = expr_static_type(expr);
    if (!src) {
        src = expr.resolved_type;
    }
    if (!src || src->kind == target->kind) return v;

    const bool src_num = is_numeric_kind(src->kind);
    const bool dst_num = is_numeric_kind(target->kind);
    if (!src_num || !dst_num) return v;

    const uint32_t c = new_reg();
    emit(IRCast{ c, v, src->kind, target->kind, ast::CastKind::ValueCast });
    return c;
}

} // namespace quant::codegen
