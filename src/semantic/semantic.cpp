#include "quant/semantic/semantic.h"
#include "quant/frontend/ast.h"
#include "quant/semantic/symbol_table.h"
#include "quant/support/compiler_context.h"
#include "quant/support/symbol_path.h"
#include "quant/comptime/evaluator.h"
#include "quant/attributes/attributes.h"
#include <cstdint>
#include <cmath>
#include <algorithm>
#include <limits>
#include <set>

#include "utils/logger.h"

#include <optional>
#include <unordered_set>
#include <utility>
#include <variant>

namespace {

symb_t::Symbol* resolve_qualified(
    quant::symb_t::SymbolTable& symbols,
    const std::vector<std::string>& path
) {
    if (path.empty()) return nullptr;
    if (path.size() == 1) return symbols.lookup(path[0]);

    auto* ns = symbols.get_current_namespace();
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
        /* Enum::Variant` (possibly namespace-qualified): resolve the enum
        first, then look the variant up in that enum only. Falling back to
        a global bare-name lookup would return an unrelated enum's variant'
        with the same name (or silently accept a nonexistent one)  */
        std::vector<std::string> enum_path(path.begin(), path.end() - 1);
        if (auto* enum_sym = resolve_qualified(symbols, enum_path)) {
            if (auto* es = std::get_if<quant::symb_t::EnumSymbol>(&enum_sym->data)) {
                auto it = es->variant_symbols.find(path.back());
                if (it != es->variant_symbols.end()) {
                    return it->second;
                }
                return nullptr;
            }
        }
    }

    return symbols.lookup(quant::support::join_namespace(path));
}

symb_t::Symbol* lookup_struct(quant::CompilerContext& ctx, const std::string& struct_name) {
    return resolve_qualified(ctx.symbols, quant::support::split_path(struct_name));
}

struct NamespacePathGuard {
    std::vector<std::string>& path;
    size_t prev_size;
    NamespacePathGuard(std::vector<std::string>& p, const std::string& name) : path(p) {
        prev_size = path.size();
        path.push_back(name);
    }
    ~NamespacePathGuard() { path.resize(prev_size); }
};

std::string full_qualified(const std::vector<std::string>& module_ns,
                           const std::vector<std::string>& ns_path,
                           const std::string& name) {
    std::vector<std::string> full = module_ns;
    full.insert(full.end(), ns_path.begin(), ns_path.end());
    full.push_back(name);
    return support::join_namespace(full);
}

std::string generic_key(const std::vector<std::string>& ns_path,
                        const std::string& name) {
    if (!ns_path.empty()) {
        auto full = ns_path;
        full.push_back(name);
        return support::join_namespace(full);
    }
    return name;
}
std::string expected_and_got(quant::CompilerContext& ctx,
                             const ast::Type* expected,
                             const ast::Type* got) {
    return "expected " + (expected ? expected->to_string(ctx) : std::string("unknown")) +
           ", got " + (got ? got->to_string(ctx) : std::string("unknown"));
}

std::string type_mismatch_error(const std::string& context,
                                quant::CompilerContext& ctx,
                                const ast::Type* expected,
                                const ast::Type* got) {
    return "Type mismatch in " + context + ": " + expected_and_got(ctx, expected, got);
}

std::string literal_range_error(const std::string& context,
                                quant::CompilerContext& ctx,
                                const ast::Type* expected,
                                const ast::Type* got) {
    return "Literal value does not fit in " + context + ": " +
           expected_and_got(ctx, expected, got);
}

} // namespace

using namespace utils::logger;

namespace quant::sm {

namespace {

template<class... Ts>
struct overloaded : Ts... {
    using Ts::operator()...;
};

template<class... Ts>
overloaded(Ts...) -> overloaded<Ts...>;

bool block_terminates(const ast::Block* block);

bool else_if_chain_terminates(const ast::ElseIfStmt* branch) {
    while (branch) {
        if (!block_terminates(branch->then_block)) return false;
        if (!branch->next) return block_terminates(branch->else_block);
        branch = branch->next;
    }
    return true;
}

bool stmt_terminates(const ast::Stmt& stmt) {
    return std::visit(overloaded{
        [](const ast::ReturnStmt&) { return true; },
        [](const ast::IfStmt& n) {
            if (!block_terminates(n.then_block)) return false;
            if (n.else_if) return else_if_chain_terminates(n.else_if);
            return block_terminates(n.else_block);
        },
        [](const ast::SwitchStmt& n) {
            if (!block_terminates(n.default_block)) return false;
            for (const auto& c : n.cases) {
                if (!block_terminates(c.body)) return false;
            }
            return true;
        },
        [](const ast::BlockStmt& n) { return block_terminates(n.body); },
        [](const ast::RegionStmt& n) { return block_terminates(n.body); },
        [](const auto&) { return false; }
    }, stmt.kind);
}

bool block_terminates(const ast::Block* block) {
    if (!block) return false;
    for (const auto* stmt : block->stmts) {
        if (stmt && stmt_terminates(*stmt)) return true;
    }
    return false;
}

using quant::types::types_equal;

bool is_numeric_kind(ast::TypeKind k) {
    return k >= TypeKind::I8 && k <= TypeKind::F64;
}

bool is_int_kind(ast::TypeKind k) {
    return k >= TypeKind::I8 && k <= TypeKind::U64;
}

bool is_signed_int_kind(ast::TypeKind k) {
    return k >= TypeKind::I8 && k <= TypeKind::I64;
}

bool is_float_kind(ast::TypeKind k) {
    return k == TypeKind::F32 || k == TypeKind::F64;
}

int numeric_size(ast::TypeKind k) {
    switch (k) {
        case TypeKind::I8:   case TypeKind::U8:   return 1;
        case TypeKind::I16:  case TypeKind::U16:  return 2;
        case TypeKind::I32:  case TypeKind::U32:
        case TypeKind::F32:                       return 4;
        case TypeKind::I64:  case TypeKind::U64:
        case TypeKind::F64:                       return 8;
        default:                                  return 0;
    }
}

// Can `from` be converted to `to` implicitly without losing information?
// Widening only; narrowing always requires an explicit `as` cast.
bool is_assignable(const ast::Type* to, const ast::Type* from);

bool can_widen(const ast::Type* to, const ast::Type* from) {
    if (!to || !from) return false;
    if (types_equal(to, from)) return true;

    const auto kf = from->kind == TypeKind::Enum
        ? TypeKind::I32
        : from->kind;
    const auto kt = to->kind;
    if (!is_numeric_kind(kf) || !is_numeric_kind(kt)) return false;

    if (is_float_kind(kf) && is_float_kind(kt))
        return numeric_size(kt) >= numeric_size(kf);
    if (is_float_kind(kf) && is_int_kind(kt))
        return false; // float -> int is always narrowing
    if (is_int_kind(kf) && is_float_kind(kt))
        return numeric_size(kt) >= numeric_size(kf); // int -> float
    // int -> int
    if (is_signed_int_kind(kf) && is_signed_int_kind(kt))
        return numeric_size(kt) >= numeric_size(kf);
    if (!is_signed_int_kind(kf) && !is_signed_int_kind(kt))
        return numeric_size(kt) >= numeric_size(kf);
    if (is_signed_int_kind(kf)) // signed -> unsigned loses negative values
        return false;
    return numeric_size(kt) > numeric_size(kf); // unsigned -> signed
}

// Usual arithmetic conversions: the common type of two numeric operands.
const ast::Type* common_type(quant::CompilerContext& ctx, const ast::Type* a, const ast::Type* b) {
    if (!a || !b) return a ? a : b;
    if (a->kind == b->kind) return a;
    if (a->kind == TypeKind::F64 || b->kind == TypeKind::F64)
        return ctx.types.get_builtin(TypeKind::F64);
    if (a->kind == TypeKind::F32 || b->kind == TypeKind::F32)
        return ctx.types.get_builtin(TypeKind::F32);

    const int sa = numeric_size(a->kind);
    const int sb = numeric_size(b->kind);
    const bool sia = is_signed_int_kind(a->kind);
    const bool sib = is_signed_int_kind(b->kind);
    if (sia == sib)
        return (sa >= sb) ? a : b;
    if (sia) // signed wins only if it can represent all unsigned values
        return (sa > sb) ? a : b;
    return (sb > sa) ? b : a;
}

// A literal between 2^63 and 2^64-1 is stored as its two's-complement bits
// with `is_unsigned` set. This keeps 0xFFFF_FFFF_FFFF_FFFF usable as u64.
struct IntLiteralInfo {
    uint64_t bits;
    bool is_unsigned;
};

bool int_literal_fits(const IntLiteralInfo& lit, ast::TypeKind k) {
    if (lit.is_unsigned) {
        switch (k) {
            case TypeKind::I8:  return lit.bits <= INT8_MAX;
            case TypeKind::I16: return lit.bits <= INT16_MAX;
            case TypeKind::I32: return lit.bits <= INT32_MAX;
            case TypeKind::I64: return lit.bits <= INT64_MAX;
            case TypeKind::U8:  return lit.bits <= UINT8_MAX;
            case TypeKind::U16: return lit.bits <= UINT16_MAX;
            case TypeKind::U32: return lit.bits <= UINT32_MAX;
            case TypeKind::U64: return true;
            default:            return false;
        }
    }

    const int64_t value = static_cast<int64_t>(lit.bits);
    switch (k) {
        case TypeKind::I8:  return value >= INT8_MIN  && value <= INT8_MAX;
        case TypeKind::I16: return value >= INT16_MIN && value <= INT16_MAX;
        case TypeKind::I32: return value >= INT32_MIN && value <= INT32_MAX;
        case TypeKind::I64: return true;
        case TypeKind::U8:  return value >= 0 && value <= UINT8_MAX;
        case TypeKind::U16: return value >= 0 && value <= UINT16_MAX;
        case TypeKind::U32: return value >= 0 && value <= UINT32_MAX;
        case TypeKind::U64: return value >= 0;
        default:            return false;
    }
}

// Returns the integer literal node behind `e`, looking through a leading
// unary minus (`-5` is parsed as UnaryExpr(Neg, IntExpr)).
const ast::IntExpr* int_literal_node(const ast::Expr* e) {
    if (!e) return nullptr;
    if (const auto* ie = std::get_if<ast::IntExpr>(&e->kind)) return ie;
    if (const auto* ue = std::get_if<ast::UnaryExpr>(&e->kind)) {
        if (ue->op == ast::UnaryOp::Neg && ue->operand)
            return std::get_if<ast::IntExpr>(&ue->operand->kind);
    }
    return nullptr;
}

bool is_int_literal(const ast::Expr* e) {
    return int_literal_node(e) != nullptr;
}

bool has_explicit_suffix(const ast::Expr* e) {
    const ast::IntExpr* ie = int_literal_node(e);
    return ie && ie->suffix != ast::TypeKind::Count;
}

// Value of an integer literal (handles the `-x` unary form).
std::optional<IntLiteralInfo> int_literal_info(const ast::Expr* e) {
    const ast::IntExpr* ie = int_literal_node(e);
    if (!ie) return std::nullopt;

    if (!std::holds_alternative<ast::UnaryExpr>(e->kind))
        return IntLiteralInfo{ static_cast<uint64_t>(ie->value), ie->is_unsigned };

    // Negated literal: it must still fit in int64_t.
    const uint64_t raw = static_cast<uint64_t>(ie->value);
    if (ie->is_unsigned) {
        constexpr uint64_t kInt64MinMagnitude = uint64_t{1} << 63;

        if (raw > kInt64MinMagnitude) return std::nullopt;
        if (raw == kInt64MinMagnitude)
            return IntLiteralInfo{ static_cast<uint64_t>(INT64_MIN), false };
        return IntLiteralInfo{ static_cast<uint64_t>(-static_cast<int64_t>(raw)), false };
    }

    if (ie->value == INT64_MIN) return std::nullopt; // -INT64_MIN overflows
    return IntLiteralInfo{ static_cast<uint64_t>(-ie->value), false };
}

bool is_float_literal(const ast::Expr* e) {
    return e && std::holds_alternative<ast::FloatExpr>(e->kind);
}

// Adapt an integer/float literal to `target` when the value fits.
// Returns true when the literal can be used as `target` (and adopts its type).
bool try_adapt_literal(const ast::Type* target, ast::Expr* value) {
    if (!target || !value) return false;
    if (!is_numeric_kind(target->kind)) return false;

    if (is_int_literal(value)) {
        if (!is_int_kind(target->kind)) return false; // int->float goes through IR cast
        // An explicit suffix pins the literal's type; regular assignability
        // rules (including safe widening) apply instead of re-adaptation.
        if (has_explicit_suffix(value)) return false;
        auto v = int_literal_info(value);
        if (!v) return false;
        if (!int_literal_fits(*v, target->kind)) return false;
        value->resolved_type = target;
        return true;
    }
    if (auto* fe = std::get_if<ast::FloatExpr>(&value->kind)) {
        if (target->kind == TypeKind::F32) {
            if (!std::isfinite(fe->value) || std::fabs(fe->value) > 3.4028234663852886e38) return false;
            value->resolved_type = target;
            return true;
        }
        if (target->kind == TypeKind::F64) {
            value->resolved_type = target;
            return true;
        }
        return false;
    }
    return false;
}

// Conservative nullability analysis: can the given pointer expression hold a
// null value at runtime? Anything not proven non-null is treated as nullable.
bool may_be_null(quant::CompilerContext& ctx, const ast::Expr* expr) {
    if (!expr) return true;

    if (std::holds_alternative<ast::NullPtrExpr>(expr->kind)) return true;

    if (const auto* ve = std::get_if<ast::VarExpr>(&expr->kind)) {
        if (auto* sym = ctx.symbols.lookup(ve->name)) {
            if (const auto* vs = std::get_if<quant::symb_t::VarSymbol>(&sym->data)) {
                return vs->may_be_null;
            }
            if (std::get_if<quant::symb_t::FuncArgSymbol>(&sym->data)) {
                // Pointer parameters may be null: callers can pass nullptr.
                return true;
            }
        }
        return true;
    }

    if (const auto* ne = std::get_if<ast::NamespaceExpr>(&expr->kind)) {
        ast::Expr tmp{*ne};
        if (auto* sym = resolve_qualified(ctx.symbols, quant::support::flatten_path(&tmp))) {
            if (const auto* vs = std::get_if<quant::symb_t::VarSymbol>(&sym->data)) {
                return vs->may_be_null;
            }
        }
        return true;
    }

    // &x never produces a null address.
    if (const auto* ue = std::get_if<ast::UnaryExpr>(&expr->kind)) {
        if (ue->op == ast::UnaryOp::AddrOf) return false;
    }

    if (const auto* ce = std::get_if<ast::CallExpr>(&expr->kind)) {
        // flatten_path only accepts VarExpr/NamespaceExpr callees; method
        // calls (FieldExpr callee) return an empty path and are unknown.
        std::vector<std::string> path;
        if (ce->callee && (std::holds_alternative<ast::VarExpr>(ce->callee->kind) ||
                           std::holds_alternative<ast::NamespaceExpr>(ce->callee->kind))) {
            path = quant::support::flatten_path(ce->callee);
        }
        // alloc() in a region and heap allocations never return null.
        if (path.size() == 1 && path[0] == "alloc") return false;
        if (path.size() == 3 && path[0] == "std" && path[1] == "heap" &&
            (path[2] == "heap_malloc" || path[2] == "heap_realloc")) return false;
        return true;
    }

    // Pointer-typed values we cannot reason about (struct fields, p[i],
    // casts, binary results) are treated as nullable.
    if (expr->resolved_type && expr->resolved_type->kind == TypeKind::Pointer) {
        if (std::holds_alternative<ast::FieldExpr>(expr->kind) ||
            std::holds_alternative<ast::IndexExpr>(expr->kind) ||
            std::holds_alternative<ast::CastExpr>(expr->kind) ||
            std::holds_alternative<ast::BinaryExpr>(expr->kind)) {
            return true;
        }
    }

    return false;
}

enum class AssignCheck { Ok, LiteralOutOfRange, Reported, Mismatch };

AssignCheck check_assignable_value(quant::CompilerContext& ctx, const ast::Type* target, ast::Expr* value) {
    if (!target || !value) return AssignCheck::Mismatch;
    if (value->resolved_type && try_adapt_literal(target, value)) return AssignCheck::Ok;
    if (is_assignable(target, value->resolved_type)) {
        const bool moving = ast::move_source(value) != nullptr;
        if (moving && target->kind != TypeKind::Struct) {
            ctx.errors.add(value->loc, "move requires an owning destination");
            return AssignCheck::Reported;
        }
        const bool fresh = value->resolved_type->kind == TypeKind::Struct &&
            (std::holds_alternative<ast::StructInitExpr>(value->kind) ||
             std::holds_alternative<ast::CallExpr>(value->kind));
        if (!moving && !fresh && ctx.symbols.has_lifecycle(target, true)) {
            ctx.errors.add(value->loc, "Cannot copy a move-only value. Use move(name) to transfer ownership");
            return AssignCheck::Reported;
        }
        // Safe references: the *T -> &T interop conversion is type-legal, but
        // a pointer that can be null cannot be turned into a reference.
        if (target->kind == TypeKind::Reference
            && value->resolved_type
            && value->resolved_type->kind == TypeKind::Pointer
            && may_be_null(ctx, value)) {
            ctx.errors.add(value->loc, "Cannot convert a pointer that may be null to a reference");
            return AssignCheck::Reported;
        }
        return AssignCheck::Ok;
    }
    if (is_int_literal(value) && is_int_kind(target->kind))
        return has_explicit_suffix(value) ? AssignCheck::Mismatch
                                          : AssignCheck::LiteralOutOfRange;
    if (is_float_literal(value) && target->kind == TypeKind::F32) return AssignCheck::LiteralOutOfRange;
    return AssignCheck::Mismatch;
}

bool is_assignable(const ast::Type* to, const ast::Type* from) {
    if (types_equal(to, from)) return true;

    auto is_ptr_like = [](TypeKind k) {
        return k == TypeKind::Pointer || k == TypeKind::Reference;
    };

    // nullptr is only assignable to pointers (never to references).
    if (from->kind == TypeKind::NullPtr) {
        return to->kind == TypeKind::Pointer;
    }
    if (to->kind == TypeKind::NullPtr) {
        return false;
    }

    // Implicit numeric widening only (no silent narrowing)
    if (can_widen(to, from))
        return true;

    // Pointer<->Reference interop (same pointed type)
    if (is_ptr_like(to->kind) && is_ptr_like(from->kind))
        return types_equal(to->pointed, from->pointed);

    // Reference<T> <-> T: auto-ref / auto-deref
    if (to->kind == TypeKind::Reference && from->kind != TypeKind::Reference)
        return types_equal(to->pointed, from);
    if (from->kind == TypeKind::Reference && to->kind != TypeKind::Reference)
        return types_equal(from->pointed, to);

    return false;
}

std::string canonical_symbol_qname(const symb_t::Symbol& sym,
                                   const std::vector<std::string>& path) {
    std::vector<std::string> parts = path;
    const bool already_qualified = parts.size() >= sym.owning_module.size()
        && std::equal(sym.owning_module.begin(), sym.owning_module.end(), parts.begin());
    if (!sym.owning_module.empty() && !already_qualified) {
        parts.insert(parts.begin(), sym.owning_module.begin(), sym.owning_module.end());
    }
    return support::join_namespace(parts);
}

void mark_overloaded_function(quant::CompilerContext& ctx,
                              const symb_t::Symbol& sym,
                              const std::vector<std::string>& path) {
    const auto* fs = std::get_if<symb_t::FuncSymbol>(&sym.data);
    if (!fs || fs->overloads.size() <= 1) return;
    ctx.overloaded_function_names.insert(canonical_symbol_qname(sym, path));
}

std::string overload_ir_name(quant::CompilerContext& ctx,
                             const symb_t::FuncOverload& ov,
                             const std::string& qname) {
    ctx.overloaded_function_names.insert(qname);
    auto& mutable_ov = const_cast<symb_t::FuncOverload&>(ov);
    if (mutable_ov.ir_name.empty()) {
        mutable_ov.ir_name = ctx.types.mangle_overload_name(qname, mutable_ov.arg_types);
    }
    return mutable_ov.ir_name;
}

void record_overload_choice(quant::CompilerContext& ctx,
                            const std::string& current_function_name,
                            const ast::CallExpr& call,
                            const std::string& ir_name) {
    const_cast<ast::CallExpr&>(call).resolved_overload_name = ir_name;
    if (!current_function_name.empty()) {
        ctx.overload_call_names[current_function_name][&call] = ir_name;
    }
}

// Cost of using `from` where `to` is expected. Lower is better; -1 means
// the conversion is not legal. Exact matches beat numeric widening, which in
// turn beats the pointer/reference interop conversions.
int overload_conversion_rank(const Type* to, const Type* from, const ast::Expr* arg) {
    if (types_equal(to, from)) return 0;
    if (!to || !from) return -1;

    // Unsuffixed literals adopt a fitting integer/float parameter type.
    if (is_numeric_kind(to->kind) && arg) {
        if (is_int_literal(arg) && !has_explicit_suffix(arg)) {
            auto lit = int_literal_info(arg);
            if (lit && int_literal_fits(*lit, to->kind)) return 1;
        }
        if (is_float_literal(arg) && (to->kind == TypeKind::F32 || to->kind == TypeKind::F64))
            return 1;
    }
    if (can_widen(to, from)) return 1;

    auto is_ptr_like = [](TypeKind k) {
        return k == TypeKind::Pointer || k == TypeKind::Reference;
    };
    if (from->kind == TypeKind::NullPtr) return to->kind == TypeKind::Pointer ? 2 : -1;
    if (to->kind == TypeKind::NullPtr) return -1;
    if (is_ptr_like(to->kind) && is_ptr_like(from->kind)
        && types_equal(to->pointed, from->pointed)) {
        return 2;
    }
    if (to->kind == TypeKind::Reference && from->kind != TypeKind::Reference
        && types_equal(to->pointed, from)) {
        return 2;
    }
    if (from->kind == TypeKind::Reference && to->kind != TypeKind::Reference
        && types_equal(from->pointed, to)) {
        return 2;
    }
    return -1;
}

const symb_t::FuncOverload* select_overload(
    const symb_t::FuncSymbol& fs,
    const std::vector<const Type*>& arg_types,
    const std::vector<bool>& deferred,
    const ast::CallExpr& call,
    quant::CompilerContext& ctx,
    const std::string& call_name,
    const SourceLocation& loc
) {
    const symb_t::FuncOverload* best = nullptr;
    int best_score = std::numeric_limits<int>::max();
    int best_count = 0;

    for (const auto& ov : fs.overloads) {
        if (ov.arg_types.size() != arg_types.size()) continue;

        int score = 0;
        bool viable = true;
        for (size_t i = 0; i < arg_types.size(); ++i) {
            if (deferred[i]) {
                const Type* param = ov.arg_types[i];
                if (!param || param->kind != TypeKind::Struct) {
                    viable = false;
                    break;
                }
                score += 2; // implicit struct literal needs its type from here
                continue;
            }
            const int rank = overload_conversion_rank(ov.arg_types[i], arg_types[i], call.args[i]);
            if (rank < 0) {
                viable = false;
                break;
            }
            score += rank;
        }
        if (!viable) continue;

        if (score < best_score) {
            best = &ov;
            best_score = score;
            best_count = 1;
        } else if (score == best_score) {
            ++best_count;
        }
    }

    if (!best) {
        ctx.errors.add(loc, "No matching overload for call to '" + call_name + "'");
        return nullptr;
    }
    if (best_count > 1) {
        ctx.errors.add(loc, "Ambiguous overloaded call to '" + call_name + "'");
        return nullptr;
    }
    return best;
}

bool inference_is_deferred(const ast::Expr* arg) {
    const auto* si = arg ? std::get_if<ast::StructInitExpr>(&arg->kind) : nullptr;
    return si && (!si->type_ref
                  || !std::holds_alternative<ast::TypeExpr>(si->type_ref->kind));
}

bool infer_generic_params(
    const ast::Type* pattern,
    const ast::Type* concrete,
    const std::vector<std::string>& generic_params,
    std::unordered_map<std::string, const ast::Type*>& subst
) {
    if (!pattern || !concrete) return false;

    if (pattern->kind == ast::TypeKind::Generic) {
        if (std::find(generic_params.begin(), generic_params.end(), pattern->struct_name) != generic_params.end()) {
            auto [it, inserted] = subst.try_emplace(pattern->struct_name, concrete);
            if (!inserted) return types_equal(it->second, concrete);
            return true;
        }
        return true;
    }

    if (pattern->kind != concrete->kind) return false;

    if (pattern->kind == ast::TypeKind::Struct) {
        auto base_of = [](const std::string& name) -> std::string {
            auto dollar = name.find('$');
            std::string base = (dollar != std::string::npos) ? name.substr(0, dollar) : name;
            auto colon = base.rfind("::");
            return (colon != std::string::npos) ? base.substr(colon + 2) : base;
        };
        if (base_of(pattern->struct_name) != base_of(concrete->struct_name)) return false;
        if (pattern->type_args.size() != concrete->type_args.size()) return false;
        for (size_t i = 0; i < pattern->type_args.size(); ++i) {
            if (!infer_generic_params(pattern->type_args[i], concrete->type_args[i], generic_params, subst))
                return false;
        }
        return true;
    }

    if (pattern->kind == ast::TypeKind::Pointer) {
        return infer_generic_params(pattern->pointed, concrete->pointed, generic_params, subst);
    }

    if (pattern->kind == ast::TypeKind::Reference) {
        if (concrete->kind != ast::TypeKind::Reference) return false;
        return infer_generic_params(pattern->pointed, concrete->pointed, generic_params, subst);
    }

    return types_equal(pattern, concrete);
}

const attrs::AttributeInfo* find_attr(const std::string& name){
	for(const auto& attr : attrs::attributes){
		if(attr.first == name){
			return &attr.second;
		}
	}
	return nullptr;
}
inline bool has_flag(attrs::AttributeTarget value, attrs::AttributeTarget flag) {
    return (static_cast<uint32_t>(value) &
            static_cast<uint32_t>(flag)) != 0;
}
std::string attr_target_to_string(attrs::AttributeTarget target)
{
    if (target == attrs::AttributeTarget::None)
        return "None";

    std::string result;

    auto append = [&](attrs::AttributeTarget flag, const char* name) {
        if ((static_cast<uint32_t>(target) &
             static_cast<uint32_t>(flag)) != 0)
        {
            if (!result.empty())
                result += " | ";

            result += name;
        }
    };

    append(attrs::AttributeTarget::Function, "Function");
    append(attrs::AttributeTarget::Variable, "Variable");
    append(attrs::AttributeTarget::Field,    "Field");
    append(attrs::AttributeTarget::Struct,   "Struct");
    append(attrs::AttributeTarget::Module,   "Module");

    return result;
}
struct ScopeGuard {
    quant::symb_t::SymbolTable& symbols;

    explicit ScopeGuard(quant::symb_t::SymbolTable& s)
        : symbols(s) {
        symbols.enter_scope();
    }

    ~ScopeGuard() {
        symbols.exit_scope();
    }
};

struct NamespaceGuard {
    quant::symb_t::SymbolTable& symbols;

    explicit NamespaceGuard(quant::symb_t::SymbolTable& s, const std::string& name)
        : symbols(s) {
        symbols.enter_namespace(name);
    }

    ~NamespaceGuard() {
        symbols.exit_namespace();
    }
};

const ast::Type* symbol_type(const quant::symb_t::Symbol& sym) {
    if (const auto* v = std::get_if<quant::symb_t::VarSymbol>(&sym.data)) {
        return v->type;
    }
    if (const auto* a = std::get_if<quant::symb_t::FuncArgSymbol>(&sym.data)) {
        return a->type;
    }
    return nullptr;
}

bool symbol_is_enum_value(const quant::symb_t::Symbol& sym) {
    if (const auto* v = std::get_if<quant::symb_t::VarSymbol>(&sym.data)) {
        return v->const_value.has_value() && !v->is_mut;
    }
    return false;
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

bool symbol_is_initialized(const quant::symb_t::Symbol& sym) {
    if (const auto* v = std::get_if<quant::symb_t::VarSymbol>(&sym.data)) {
        return v->is_initialized;
    }
    if (std::get_if<quant::symb_t::FuncArgSymbol>(&sym.data)) {
        return true;
    }
    if (std::get_if<quant::symb_t::StructSymbol>(&sym.data)) {
        return true;
    }
    if (std::get_if<quant::symb_t::EnumSymbol>(&sym.data)) {
        return true;
    }
    if (std::get_if<quant::symb_t::FuncSymbol>(&sym.data)) {
        return true;
    }
    return false;
}

void mark_symbol_initialized(quant::symb_t::Symbol& sym) {
    if (auto* v = std::get_if<quant::symb_t::VarSymbol>(&sym.data)) {
        v->is_initialized = true;
    }
}

bool struct_field_has_default_marker(const quant::symb_t::StructSymbol& ss, size_t i) {
    if (i < ss.field_has_default.size() && ss.field_has_default[i]) {
        return true;
    }
    if (i < ss.field_attributes.size()) {
        for (const auto& a : ss.field_attributes[i]) {
            if (a.name == "init") return true;
        }
    }
    return false;
}

void mark_all_struct_fields_initialized(quant::CompilerContext& ctx, quant::symb_t::VarSymbol& vs) {
    if (!vs.type || vs.type->kind != TypeKind::Struct) return;
    auto* sym = lookup_struct(ctx, vs.type->struct_name);
    if (!sym) return;
    auto* ss = std::get_if<quant::symb_t::StructSymbol>(&sym->data);
    if (!ss) return;
    for (const auto& name : ss->field_names) {
        vs.initialized_fields.insert(name);
    }
}

void seed_struct_field_defaults(quant::CompilerContext& ctx, quant::symb_t::VarSymbol& vs) {
    if (!vs.type || vs.type->kind != TypeKind::Struct) return;
    auto* sym = lookup_struct(ctx, vs.type->struct_name);
    if (sym) {
        if (auto* ss = std::get_if<quant::symb_t::StructSymbol>(&sym->data)) {
            for (size_t i = 0; i < ss->field_names.size(); ++i) {
                if (struct_field_has_default_marker(*ss, i)) {
                    vs.initialized_fields.insert(ss->field_names[i]);
                } else if (ctx.types.get_field_default_value(vs.type->struct_name, ss->field_names[i])) {
                    vs.initialized_fields.insert(ss->field_names[i]);
                }
            }
            return;
        }
    }
    // Fallback via type metadata.
    if (const auto* fields = ctx.types.get_struct_fields(vs.type->struct_name)) {
        const auto* attrs = ctx.types.get_struct_field_attrs(vs.type->struct_name);
        for (size_t i = 0; i < fields->size(); ++i) {
            const auto& fname = (*fields)[i].first;
            bool init = ctx.types.get_field_default_value(vs.type->struct_name, fname) != nullptr;
            if (!init && attrs && i < attrs->size()) {
                for (const auto& a : (*attrs)[i]) {
                    if (a.name == "init") { init = true; break; }
                }
            }
            if (init) vs.initialized_fields.insert(fname);
        }
    }
}

bool struct_field_is_initialized(quant::CompilerContext& ctx,
                                 const quant::symb_t::VarSymbol& vs,
                                 const std::string& field_name) {
    if (vs.initialized_fields.count(field_name)) return true;
    if (!vs.type || vs.type->kind != TypeKind::Struct) return false;
    auto* sym = lookup_struct(ctx, vs.type->struct_name);
    if (sym) {
        if (auto* ss = std::get_if<quant::symb_t::StructSymbol>(&sym->data)) {
            for (size_t i = 0; i < ss->field_names.size(); ++i) {
                if (ss->field_names[i] == field_name) {
                    if (struct_field_has_default_marker(*ss, i)) return true;
                    break;
                }
            }
        }
    }
    // Fallback: defaults/init markers visible through type metadata (e.g.
    // generic struct definitions / instantiated concrete types).
    if (ctx.types.get_field_default_value(vs.type->struct_name, field_name)) {
        return true;
    }
    if (const auto* attrs = ctx.types.get_struct_field_attrs(vs.type->struct_name)) {
        if (const auto* fields = ctx.types.get_struct_fields(vs.type->struct_name)) {
            for (size_t i = 0; i < fields->size() && i < attrs->size(); ++i) {
                if ((*fields)[i].first == field_name) {
                    for (const auto& a : (*attrs)[i]) {
                        if (a.name == "init") return true;
                    }
                    break;
                }
            }
        }
    }
    return false;
}

const ast::Type* resolve_struct_field(
    CompilerContext& ctx,
    const ast::Type* base_type,
    const std::string& field_name,
    const std::vector<std::string>& module_namespace,
    const SourceLocation& loc
) {
    if (!base_type) {
        return nullptr;
    }

    // Auto-deref references and pointers
    if (base_type->kind == ast::TypeKind::Reference && base_type->pointed) {
        base_type = base_type->pointed;
    }
    if (base_type->kind == ast::TypeKind::Pointer && base_type->pointed) {
        base_type = base_type->pointed;
    }

    if (base_type->kind != ast::TypeKind::Struct) {
        ctx.errors.add(loc, "Field access on non-struct type: got '" +
                            base_type->to_string(ctx) + "'");
        return nullptr;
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
        ctx.errors.add(loc, "Unknown struct: " + base_type->struct_name);
        return nullptr;
    }

    auto* ss = std::get_if<quant::symb_t::StructSymbol>(&sym->data);
    if (!ss) {
        ctx.errors.add(loc, "Invalid struct symbol: " + base_type->struct_name);
        return nullptr;
    }

    for (size_t i = 0; i < ss->field_names.size(); ++i) {
        if (ss->field_names[i] == field_name) {
            // Field visibility check
            bool field_private = false;
            for (const auto& fa : ss->field_attributes[i]) {
                if (fa.name == "private") {
                    field_private = true;
                    break;
                }
            }
            if (field_private && sym->owning_module != module_namespace) {
                ctx.errors.add(loc, "Cannot access private field '" + field_name + "' of struct '"
                    + base_type->struct_name + "' from outside its module");
                return nullptr;
            }
            return ss->field_types[i];
        }
    }

    ctx.errors.add(loc, "Unknown field '" + field_name + "' on struct '" +
                        base_type->struct_name + "'");
    return nullptr;
}

const ast::VarExpr* get_root_var(const ast::Expr* expr) {
    if (!expr) {
        return nullptr;
    }

    if (const auto* v = std::get_if<ast::VarExpr>(&expr->kind)) {
        return v;
    }

    if (const auto* f = std::get_if<ast::FieldExpr>(&expr->kind)) {
        return get_root_var(f->base);
    }

    return nullptr;
}

// Mark the variable as nullable if a null value is assigned to it.
void mark_may_be_null(quant::CompilerContext& ctx, const ast::Expr* target, const ast::Expr* value) {
    if (!target || !value) return;

    quant::symb_t::Symbol* sym = nullptr;
    if (const auto* var = std::get_if<ast::VarExpr>(&target->kind)) {
        sym = ctx.symbols.lookup(var->name);
    } else if (const auto* ne = std::get_if<ast::NamespaceExpr>(&target->kind)) {
        ast::Expr tmp{*ne};
        sym = resolve_qualified(ctx.symbols, quant::support::flatten_path(&tmp));
    }
    if (!sym) return;

    auto* vs = std::get_if<quant::symb_t::VarSymbol>(&sym->data);
    if (!vs || !vs->type) return;
    if (vs->type->kind == TypeKind::Pointer && may_be_null(ctx, value)) {
        vs->may_be_null = true;
    }
}

} // namespace

namespace {
    bool has_attr(const std::vector<ast::Attribute>& attrs, const std::string& name) {
        for (const auto& a : attrs) {
            if (a.name == name) return true;
        }
        return false;
    }
}

void SemanticAnalyzer::analyze(const std::vector<ast::Stmt*>& stmts, modules::Module* mod) {
    current_module = mod;
    ctx.symbols.set_current_module_ns(module_namespace);

    // Process @hide / @unhide toggles and apply visibility.
    // @hide makes all subsequent declarations private by default;
    // @unhide reverts to public by default.
    // Individual @public / @private override the current mode.
    if (current_module) {
        bool hidden = false;

        for (auto* stmt : stmts) {
            if (!stmt) continue;
            std::visit(overloaded{
                [&](ast::FuncStmt& fn) {
                    for (auto it = fn.attributes.begin(); it != fn.attributes.end(); ) {
                        if (it->name == "hide") {
                            hidden = true;
                            it = fn.attributes.erase(it);
                        } else if (it->name == "unhide") {
                            hidden = false;
                            it = fn.attributes.erase(it);
                        } else {
                            ++it;
                        }
                    }
                    if (hidden && !has_attr(fn.attributes, "public") && !has_attr(fn.attributes, "private")) {
                        fn.attributes.push_back({"private", {}});
                    }
                },
                [&](ast::StructDecl& str) {
                    for (auto it = str.attributes.begin(); it != str.attributes.end(); ) {
                        if (it->name == "hide") {
                            hidden = true;
                            it = str.attributes.erase(it);
                        } else if (it->name == "unhide") {
                            hidden = false;
                            it = str.attributes.erase(it);
                        } else {
                            ++it;
                        }
                    }
                    if (hidden && !has_attr(str.attributes, "public") && !has_attr(str.attributes, "private")) {
                        str.attributes.push_back({"private", {}});
                    }
                    // Apply hidden state to struct methods and fields
                    for (auto& value : str.fields) {
                        if (auto* fn = std::get_if<ast::FuncStmt>(&value)) {
                            for (auto it = fn->attributes.begin(); it != fn->attributes.end(); ) {
                                if (it->name == "hide") {
                                    hidden = true;
                                    it = fn->attributes.erase(it);
                                } else if (it->name == "unhide") {
                                    hidden = false;
                                    it = fn->attributes.erase(it);
                                } else {
                                    ++it;
                                }
                            }
                            if (hidden && !has_attr(fn->attributes, "public") && !has_attr(fn->attributes, "private")) {
                                fn->attributes.push_back({"private", {}});
                            }
                        } else if (auto* field = std::get_if<ast::StructField>(&value)) {
                            for (auto it = field->attributes.begin(); it != field->attributes.end(); ) {
                                if (it->name == "hide") {
                                    hidden = true;
                                    it = field->attributes.erase(it);
                                } else if (it->name == "unhide") {
                                    hidden = false;
                                    it = field->attributes.erase(it);
                                } else {
                                    ++it;
                                }
                            }
                            if (hidden && !has_attr(field->attributes, "public") && !has_attr(field->attributes, "private")) {
                                field->attributes.push_back({"private", {}});
                            }
                        }
                    }
                },
                [&](ast::VarDecl& var) {
                    for (auto it = var.attributes.begin(); it != var.attributes.end(); ) {
                        if (it->name == "hide") {
                            hidden = true;
                            it = var.attributes.erase(it);
                        } else if (it->name == "unhide") {
                            hidden = false;
                            it = var.attributes.erase(it);
                        } else {
                            ++it;
                        }
                    }
                    if (hidden && !has_attr(var.attributes, "public") && !has_attr(var.attributes, "private")) {
                        var.attributes.push_back({"private", {}});
                    }
                },
                [&](ast::EnumDecl& enm) {
                    for (auto it = enm.attributes.begin(); it != enm.attributes.end(); ) {
                        if (it->name == "hide") {
                            hidden = true;
                            it = enm.attributes.erase(it);
                        } else if (it->name == "unhide") {
                            hidden = false;
                            it = enm.attributes.erase(it);
                        } else {
                            ++it;
                        }
                    }
                    if (hidden && !has_attr(enm.attributes, "public") && !has_attr(enm.attributes, "private")) {
                        enm.attributes.push_back({"private", {}});
                    }
                },
                [&](ast::ModuleDecl& mod_decl) {
                    for (auto it = mod_decl.attributes.begin(); it != mod_decl.attributes.end(); ) {
                        if (it->name == "hide") {
                            hidden = true;
                            current_module->attributes.push_back({"hide", {}});
                            it = mod_decl.attributes.erase(it);
                        } else if (it->name == "unhide") {
                            hidden = false;
                            it = mod_decl.attributes.erase(it);
                        } else {
                            ++it;
                        }
                    }
                },
                [&](const auto&) {}
            }, stmt->kind);
        }
    }

    for (const auto& part : module_namespace) {
        ctx.symbols.enter_namespace(part);
    }

    // Resolve module-level `using` imports before declaration collection so
    // that bare imported names (structs, enums, functions) in signatures get
    // canonicalized to their owning-module types during collect_declarations.
    for (auto* stmt : stmts) {
        if (!stmt) continue;
        if (std::holds_alternative<ast::UsingStmt>(stmt->kind)) {
            analyze_using(std::get<ast::UsingStmt>(stmt->kind), stmt->loc);
        }
    }

    collect_declarations(stmts);

    for (auto* stmt : stmts) {
        analyze_stmt(stmt);
    }

    for (size_t i = 0; i < module_namespace.size(); ++i) {
        ctx.symbols.exit_namespace();
    }
}

const ast::Type* SemanticAnalyzer::canonicalize_struct_type(const ast::Type* type) {
    if (!type) return type;

    if (type->kind == TypeKind::Pointer && type->pointed) {
        const ast::Type* new_pointed = canonicalize_struct_type(type->pointed);
        if (new_pointed != type->pointed) return ctx.types.get_pointer(new_pointed);
        return type;
    }
    if (type->kind == TypeKind::Reference && type->pointed) {
        const ast::Type* new_pointed = canonicalize_struct_type(type->pointed);
        if (new_pointed != type->pointed) return ctx.types.get_reference(new_pointed);
        return type;
    }
    if (type->kind != TypeKind::Struct) return type;

    // Canonicalize nested type arguments first so they are qualified
    // consistently even when the outer struct name cannot be resolved
    // (e.g. vec<vec<Token>> keeps a qualified inner arg).
    std::vector<const ast::Type*> new_args;
    bool args_changed = false;
    for (const auto* arg : type->type_args) {
        const ast::Type* new_arg = canonicalize_struct_type(arg);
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
    auto* sym = lookup_struct(ctx, base);

    if (sym) {
        if (const auto* es =  std::get_if<symb_t::EnumSymbol>(&sym->data)) {
            return es->type;
        }
    }
    if (type->type_args.empty()) {
        auto* ss = ctx.symbols.struct_info(type);
        if (ss && !ss->qualified_name.empty()) return ctx.types.get_struct(ss->qualified_name);
    }
    // Keep the existing handling for qualified structs.
    if (base.find("::") != std::string::npos) {
        if (args_changed) {
            return ctx.types.get_deferred_generic(base, new_args);
        }
        return type;
    }

    if (!sym || sym->owning_module.empty()) {
        if (args_changed) return ctx.types.get_deferred_generic(base, new_args);
        return type;
    }

    // Enum names used as types resolve to i32.
    if (std::holds_alternative<symb_t::EnumSymbol>(sym->data)) {
        return ctx.types.get_builtin(TypeKind::I32);
    }

    std::string canonical = support::join_namespace(sym->owning_module) + "::" + base;
    if (canonical == type->struct_name) {
        if (args_changed) return ctx.types.get_deferred_generic(base, new_args);
        return type;
    }

    if (!type->type_args.empty()) {
        return ctx.types.get_deferred_generic(canonical, new_args);
    }
    return ctx.types.get_struct(canonical);
}

void SemanticAnalyzer::apply_struct_init_expected(ast::Expr* expr, const ast::Type* expected) {
    if (!expr || !expected)
        return;
    auto* si = std::get_if<ast::StructInitExpr>(&expr->kind);
    if (!si)
        return;
    // Explicit `T{...}` already carries its type. Only implicit `{...}` needs
    // the enclosing context; this is not general type inference.
    if (si->type_ref && !std::holds_alternative<ast::TypeExpr>(si->type_ref->kind))
        return;

    const ast::Type* resolved = expected;
    if (current_type_subst && !current_type_subst->empty())
        resolved = ctx.types.substitute_type(resolved, *current_type_subst);

    if (!resolved || resolved->kind != TypeKind::Struct)
        return;

    resolved = canonicalize_struct_type(resolved);
    si->type_ref = memory::make<ast::Expr>(ctx.ast_arena, ast::TypeExpr{resolved}, expr->loc);
}

void SemanticAnalyzer::collect_declarations(const std::vector<ast::Stmt*>& stmts) {
    for (auto* stmt : stmts) {
        if (!stmt) {
            continue;
        }

        ErrorLocationScope location_scope(ctx.errors, stmt->loc);

        std::visit(overloaded{
            [&](const ast::FuncStmt& fn) {
                if (fn.name == "move" && namespace_path.empty()) {
                    ctx.errors.add(stmt->loc, "move is a built-in operation");
                    return;
                }
                auto& f = const_cast<ast::FuncStmt&>(fn);
                f.return_type = canonicalize_struct_type(f.return_type);
                for (auto& arg : f.args) {
                    arg.type = canonicalize_struct_type(arg.type);
                }
                if (!fn.type_params.empty()) {
                    types::GenericFuncDef def;
                    def.params = fn.type_params;
                    def.args = fn.args;
                    def.return_type = fn.return_type;
                    def.body = fn.body;
                    def.attributes = fn.attributes;
                    def.module_namespace = module_namespace;
                    def.module_namespace.insert(
                        def.module_namespace.end(), namespace_path.begin(), namespace_path.end());
                    std::string qualified = generic_key(namespace_path, fn.name);
                    ctx.types.register_generic_func(qualified, def);
                    std::string full_q = full_qualified(module_namespace, namespace_path, fn.name);
                    if (full_q != qualified) {
                        ctx.types.register_generic_func(full_q, def);
                    }
                } else {
                    if (!ctx.symbols.declare(fn)) {
                        ctx.errors.add(stmt->loc, "Function redeclaration: " + fn.name);
                        return;
                    }
                    if (auto* sym = ctx.symbols.lookup(fn.name)) {
                        std::vector<std::string> fn_path = namespace_path;
                        fn_path.push_back(fn.name);
                        mark_overloaded_function(ctx, *sym, fn_path);
                    }
                }
            },
            [&](const ast::StructDecl& str) {
                // Only struct fields (not methods) participate in layout and
                // generic substitution; methods are bound to the struct symbol.
                auto collect_fields = [](const std::vector<ast::StructValue>& values) {
                    std::vector<ast::StructField> fields;
                    for (const auto& value : values) {
                        if (const auto* field = std::get_if<ast::StructField>(&value)) {
                            fields.push_back(*field);
                        }
                    }
                    return fields;
                };

                if (!str.type_params.empty()) {
                    types::GenericStructDef def;
                    def.params = str.type_params;
                    def.fields = collect_fields(str.fields);
                    for (const auto& value : str.fields) {
                        if (const auto* fn = std::get_if<ast::FuncStmt>(&value)) {
                            def.methods.push_back(*fn);
                        }
                    }
                    def.module_namespace = module_namespace;
                    def.module_namespace.insert(
                        def.module_namespace.end(), namespace_path.begin(), namespace_path.end());
                    ctx.types.register_generic_struct(str.name, def);
                    std::string qualified = generic_key(namespace_path, str.name);
                    if (qualified != str.name) {
                        ctx.types.register_generic_struct(qualified, def);
                    }
                    std::string full_q = full_qualified(module_namespace, namespace_path, str.name);
                    if (full_q != qualified && full_q != str.name) {
                        ctx.types.register_generic_struct(full_q, def);
                    }
                } else {
                    // Canonicalize AST field types before declare() so the
                    for (auto& value : const_cast<std::vector<ast::StructValue>&>(str.fields)) {
                        if (auto* field = std::get_if<ast::StructField>(&value)) {
                            field->type = canonicalize_struct_type(field->type);
                        }
                    }
                    for (auto& value : const_cast<std::vector<ast::StructValue>&>(str.fields)) {
                        const auto* fn = std::get_if<ast::FuncStmt>(&value);
                        if (!fn) continue;
                        auto& f = const_cast<ast::FuncStmt&>(*fn);
                        f.return_type = canonicalize_struct_type(f.return_type);
                        for (auto& arg : f.args) {
                            arg.type = canonicalize_struct_type(arg.type);
                        }
                    }
                    // Methods may be overloaded: identity is the full
                    // signature, not just the method name.
                    std::unordered_set<std::string> method_signatures;
                    for (const auto& value : str.fields) {
                        const auto* fn = std::get_if<ast::FuncStmt>(&value);
                        if (!fn) continue;
                        std::vector<const Type*> arg_types;
                        arg_types.reserve(fn->args.size());
                        for (const auto& arg : fn->args) arg_types.push_back(arg.type);
                        const std::string key = ctx.types.mangle_overload_name(fn->name, arg_types);
                        if (!method_signatures.insert(key).second) {
                            ctx.errors.add(stmt->loc, "Method redeclaration: " + str.name +
                                                      "::" + fn->name);
                        }
                    }
                    if (!ctx.symbols.declare(str)) {
                        ctx.errors.add(stmt->loc, "Struct redeclaration: " + str.name);
                        return;
                    }
                    // Also canonicalize the symbol table's copy and
                    // update TypeContext for cross-module type_size.
                    auto* ssym = ctx.symbols.lookup(str.name);
                    if (auto* ss = std::get_if<symb_t::StructSymbol>(&ssym->data)) {
                        for (auto& ft : ss->field_types) {
                            ft = canonicalize_struct_type(ft);
                        }
                    }
                    // Canonicalize method parameter/return types in the symbol table and AST
                    // so method calls and body analysis use consistent qualified types.
                    for (const auto& value : str.fields) {
                        const auto* fn = std::get_if<ast::FuncStmt>(&value);
                        if (!fn) continue;
                        auto& f = const_cast<ast::FuncStmt&>(*fn);
                        f.return_type = canonicalize_struct_type(f.return_type);
                        for (auto& arg : f.args) {
                            arg.type = canonicalize_struct_type(arg.type);
                        }
                        auto* msym = ctx.symbols.lookup(str.name + "::" + fn->name);
                        if (!msym) continue;
                        auto* fs = std::get_if<symb_t::FuncSymbol>(&msym->data);
                        if (!fs) continue;

                        std::vector<std::string> method_path = namespace_path;
                        method_path.push_back(str.name);
                        method_path.push_back(fn->name);
                        mark_overloaded_function(ctx, *msym, method_path);

                        std::vector<const Type*> arg_types;
                        arg_types.reserve(fn->args.size());
                        for (const auto& arg : fn->args) arg_types.push_back(arg.type);

                        for (auto& ov : fs->overloads) {
                            // Prefer AST identity: the symbol was declared from
                            // this very node, before its types were qualified.
                            if (ov.func_decl != fn) {
                                if (ov.arg_types.size() != arg_types.size()) continue;
                                bool same = true;
                                for (size_t i = 0; i < arg_types.size(); ++i) {
                                    if (!types_equal(ov.arg_types[i], arg_types[i])) {
                                        same = false;
                                        break;
                                    }
                                }
                                if (!same) continue;
                            }
                            ov.return_type = canonicalize_struct_type(fn->return_type);
                            for (auto& at : ov.arg_types) {
                                at = canonicalize_struct_type(at);
                            }
                        }
                    }
                    // Also register in TypeContext so type_size can find fields cross-module
                    std::vector<ast::StructField> fields = collect_fields(str.fields);
                    for (auto& f : fields) {
                        f.type = canonicalize_struct_type(f.type);
                    }
                    std::vector<std::pair<std::string, const ast::Type*>> field_pairs;
                    for (const auto& f : fields) {
                        field_pairs.emplace_back(f.name, f.type);
                    }
                    std::vector<std::vector<ast::Attribute>> field_attrs;
                    for (const auto& f : fields) {
                        field_attrs.push_back(f.attributes);
                    }
                    ctx.types.register_struct(str.name, field_pairs, field_attrs);
                    std::string qualified = generic_key(namespace_path, str.name);
                    if (qualified != str.name) {
                        ctx.types.register_struct(qualified, field_pairs, field_attrs);
                    }
                    std::string full_q = full_qualified(module_namespace, namespace_path, str.name);
                    if (full_q != qualified && full_q != str.name) {
                        ctx.types.register_struct(full_q, field_pairs, field_attrs);
                    }
                }
            },
            [&](const ast::NamespaceStmt& ns) {
                NamespaceGuard guard(ctx.symbols, ns.name);
                NamespacePathGuard path_guard(namespace_path, ns.name);
                if (ns.body) {
                    collect_declarations(ns.body->stmts);
                }
            },
            [&](const ast::DynamicStmt& d) {
                // Register the @onbegin/@onend functions of each dynamic
                // construct as module-level symbols, like other top-level
                // functions.
                if (!d.body) return;
                for (const auto* s : d.body->stmts) {
                    if (!s) continue;
                    if (const auto* fn = std::get_if<ast::FuncStmt>(&s->kind)) {
                        if (!ctx.symbols.declare(*fn)) {
                            ctx.errors.add(s->loc, "Function redeclaration: " + fn->name);
                        }
                    }
                }
            },
            [&](const ast::EnumDecl& enm) {
                const ast::Type* enum_type = ctx.types.get_enum(
                    full_qualified(module_namespace, namespace_path, enm.name)
                );

                if (!ctx.symbols.declare_enum(
                        enm.name,
                        enm.variants,
                        enm.attributes,
                        enum_type)) {
                    ctx.errors.add(stmt->loc, "Enum redeclaration: " + enm.name);
                    return;
                }
            },
            [&](const ast::ModuleDecl&) {},
            [&](const auto&) {}
        }, stmt->kind);
    }
}

void SemanticAnalyzer::analyze_stmt(ast::Stmt* stmt) {
    if (!stmt) return;

    ErrorLocationScope location_scope(ctx.errors, stmt->loc);

    // An outer owner must stay live on every path that reaches the next statement.
    const size_t saved_scope = move_scope;
    if (std::holds_alternative<ast::IfStmt>(stmt->kind) ||
        std::holds_alternative<ast::WhileStmt>(stmt->kind) ||
        std::holds_alternative<ast::SwitchStmt>(stmt->kind))
        move_scope = ctx.symbols.scope_depth() + 1;

    std::visit(overloaded{
        [&](ast::VarDecl& n) { analyze_var_decl(n, stmt->loc); },
        [&](ast::StructDecl& n) { analyze_struct_decl(n, stmt->loc); },
        [&](const ast::EnumDecl& n) { analyze_enum_decl(n, stmt->loc); },
        [&](const ast::NamespaceStmt& n) { analyze_namespace_stmt(n); },
        [&](const ast::ExprStmt& n) { analyze_expr_stmt(n); },
        [&](const ast::ReturnStmt& n) { analyze_return(n, stmt->loc); },
        [&](const ast::BreakStmt& n) { analyze_break(n, stmt->loc); },
        [&](const ast::ContinueStmt& n) { analyze_continue(n, stmt->loc); },
        [&](const ast::FuncStmt& n) { analyze_func(n, stmt->loc); },
        [&](const ast::IfStmt& n) { analyze_if(n); },
        [&](const ast::WhileStmt& n) { analyze_while(n); },
        [&](const ast::BlockStmt& n) { analyze_block(n.body); },
        [&](ast::SwitchStmt& n) { analyze_switch(n, stmt->loc); },
        [&](const ast::ModuleDecl&) {},
        [&](const ast::LoadStmt&) {},
        [&](const ast::UsingStmt& n) { analyze_using(n, stmt->loc); },
        [&](const ast::RegionStmt& n) { analyze_region(n); },
        [&](ast::DynamicStmt& n){ analyze_dynamic_stmt(n, stmt->loc);},
        [&](const auto&) {
            ctx.errors.add(stmt->loc, "Unsupported statement node in semantic analysis");
            return;
        }
    }, stmt->kind);
    move_scope = saved_scope;
}

std::optional<int64_t> SemanticAnalyzer::try_eval_const(const ast::Expr* expr) {
    if (!expr) return std::nullopt;
    if (const auto* ie = std::get_if<ast::IntExpr>(&expr->kind)) {
        return ie->value;
    }
    if (const auto* be = std::get_if<ast::BoolExpr>(&expr->kind)) {
        return be->value ? 1 : 0;
    }
    if (const auto* ce = std::get_if<ast::CharExpr>(&expr->kind)) {
        return ce->value;
    }
    if (const auto* ve = std::get_if<ast::VarExpr>(&expr->kind)) {
        auto* sym = ctx.symbols.lookup(ve->name);
        if (sym && std::holds_alternative<symb_t::VarSymbol>(sym->data)) {
            return std::get<symb_t::VarSymbol>(sym->data).const_value;
        }
    }
    if (const auto* ne = std::get_if<ast::NamespaceExpr>(&expr->kind)) {
        auto tmp = ast::Expr{ *ne };
        auto* sym = resolve_qualified(ctx.symbols, support::flatten_path(&tmp));
        if (sym && std::holds_alternative<symb_t::VarSymbol>(sym->data)) {
            return std::get<symb_t::VarSymbol>(sym->data).const_value;
        }
    }
    if (const auto* ue = std::get_if<ast::UnaryExpr>(&expr->kind)) {
        if (ue->op == ast::UnaryOp::Not) {
            auto val = try_eval_const(ue->operand);
            if (val) return *val == 0 ? 1 : 0;
        }
        return std::nullopt;
    }
    if (const auto* be = std::get_if<ast::BinaryExpr>(&expr->kind)) {
        auto lhs = try_eval_const(be->lhs);
        auto rhs = try_eval_const(be->rhs);
        if (!lhs || !rhs) return std::nullopt;
        switch (be->op) {
            case ast::BinaryOp::Eq:  return *lhs == *rhs ? 1 : 0;
            case ast::BinaryOp::Neq: return *lhs != *rhs ? 1 : 0;
            case ast::BinaryOp::Lt:  return *lhs <  *rhs ? 1 : 0;
            case ast::BinaryOp::Lte: return *lhs <= *rhs ? 1 : 0;
            case ast::BinaryOp::Gt:  return *lhs >  *rhs ? 1 : 0;
            case ast::BinaryOp::Gte: return *lhs >= *rhs ? 1 : 0;
            default: return std::nullopt;
        }
    }
    return std::nullopt;
}

std::optional<int64_t> SemanticAnalyzer::eval_guard_cond(const ast::Expr* expr, const std::string& struct_name) {
    if (!expr) return std::nullopt;

    if (const auto* ie = std::get_if<ast::IntExpr>(&expr->kind)) {
        return ie->value;
    }
    if (const auto* be = std::get_if<ast::BoolExpr>(&expr->kind)) {
        return be->value ? 1 : 0;
    }
    if (const auto* ce = std::get_if<ast::CharExpr>(&expr->kind)) {
        return ce->value;
    }

    // Resolve field references to their default values in the struct definition
    if (const auto* fe = std::get_if<ast::FieldExpr>(&expr->kind)) {
        const ast::Expr* def_val = ctx.types.get_field_default_value(struct_name, fe->field);
        if (def_val) return eval_guard_cond(def_val, struct_name);
        return std::nullopt;
    }

    // Also resolve bare VarExpr that reference struct fields (e.g. @guard(has_value))
    if (const auto* ve = std::get_if<ast::VarExpr>(&expr->kind)) {
        // First try to resolve as a struct field
        const ast::Expr* def_val = ctx.types.get_field_default_value(struct_name, ve->name);
        if (def_val) return eval_guard_cond(def_val, struct_name);
        // Fallback to regular variable lookup
        return try_eval_const(expr);
    }

    // Unary NOT
    if (const auto* ue = std::get_if<ast::UnaryExpr>(&expr->kind)) {
        if (ue->op == ast::UnaryOp::Not) {
            auto val = eval_guard_cond(ue->operand, struct_name);
            if (val) return *val == 0 ? 1 : 0;
        }
        return std::nullopt;
    }

    // Binary comparisons
    if (const auto* be = std::get_if<ast::BinaryExpr>(&expr->kind)) {
        auto lhs = eval_guard_cond(be->lhs, struct_name);
        auto rhs = eval_guard_cond(be->rhs, struct_name);
        if (!lhs || !rhs) return std::nullopt;
        switch (be->op) {
            case ast::BinaryOp::Eq:  return *lhs == *rhs ? 1 : 0;
            case ast::BinaryOp::Neq: return *lhs != *rhs ? 1 : 0;
            case ast::BinaryOp::Lt:  return *lhs <  *rhs ? 1 : 0;
            case ast::BinaryOp::Lte: return *lhs <= *rhs ? 1 : 0;
            case ast::BinaryOp::Gt:  return *lhs >  *rhs ? 1 : 0;
            case ast::BinaryOp::Gte: return *lhs >= *rhs ? 1 : 0;
            default: return std::nullopt;
        }
    }

    return std::nullopt;
}

void SemanticAnalyzer::analyze_var_decl(ast::VarDecl& var, const SourceLocation& loc) {
    if (!var.type) {
        ctx.errors.add(loc, "Variable declaration missing type: " + var.name);
        return;
    }

    // Mutable variables outside dynamic constructs are banned: dynamics are
    // the only place where global buffers may live.
    if (var.is_mut && dynamic_depth == 0 && !current_function_return_type) {
        ctx.errors.add(loc, "Mutable variables are not allowed outside dynamic constructs");
    }

    // Substitute generic type params if in a concrete instantiation context
    const ast::Type* resolved_type = var.type;
    if (current_type_subst && !current_type_subst->empty()) {
        resolved_type = ctx.types.substitute_type(var.type, *current_type_subst);
    }
    resolved_type = canonicalize_struct_type(resolved_type);
    if ((!current_type_subst || current_type_subst->empty()) && resolved_type->kind != var.type->kind) {
        var.type = resolved_type;
    }

    for (const auto& attr : var.attributes) {
        analyze_attribute(attr, attrs::AttributeTarget::Variable, loc);
    }

    bool has_init = false;
    bool has_guard = false;
    for (const auto& attr : var.attributes) {
        if (attr.name == "init"){
            has_init = true;
        }
        else if (attr.name == "guard" && !attr.args.empty()) {
            auto* guard_type = analyze_expr(attr.args[0]);
            if (!guard_type) continue;
            has_guard = true;
        }
    }

    const size_t errors = ctx.errors.count();
    prepare_lifecycle(resolved_type, loc);
    if (ctx.errors.count() != errors) return;
    bool initializer_ok = true;
    if (var.value) {
        // Give implicit `{...}` initializers the declared type. Refresh it
        // each analysis because generic bodies are shared.
        apply_struct_init_expected(var.value, resolved_type);
        const ast::Type* value_type = analyze_expr(var.value, true);
        if (!value_type) {
            initializer_ok = false;
        } else {
            AssignCheck chk = check_assignable_value(ctx, resolved_type, var.value);
            if (chk != AssignCheck::Ok) {
                initializer_ok = false;
                if (chk != AssignCheck::Reported) {
                    const std::string context = "variable initialization of '" + var.name + "'";
                    if (chk == AssignCheck::LiteralOutOfRange)
                        ctx.errors.add(var.value->loc, literal_range_error(context, ctx, resolved_type, value_type));
                    else
                        ctx.errors.add(var.value->loc, type_mismatch_error(context, ctx, resolved_type, value_type));
                }
            }
        }
    } else if (!var.is_mut && !has_init) {
        ctx.errors.add(loc, "Immutable variable must be initialized: " + var.name);
        initializer_ok = false;
    }

    // Declare with resolved type. A declaration with a broken initializer is
    // still declared, so later uses do not turn into bogus "undefined
    // variable" errors. It is marked initialized because its own error was
    // already reported.
    const bool var_may_be_null = resolved_type && resolved_type->kind == TypeKind::Pointer
        && (!var.value || may_be_null(ctx, var.value));
    // For struct-typed locals, treat the container as initialized so fields can
    // be assigned/read individually; per-field initialization is tracked
    // separately. (@init or value init fully initializes all fields.)
    const bool is_struct_container =
        resolved_type && resolved_type->kind == TypeKind::Struct && !var.value;
    const bool declared_initialized =
        var.value != nullptr ||
        (has_init && !var.value) ||
        is_struct_container ||
        !initializer_ok;
    if (!ctx.symbols.declare_symbol(var.name, symb_t::Symbol{
        var.name,
        symb_t::VarSymbol{resolved_type, var.is_mut, declared_initialized, {}, nullptr, var_may_be_null},
        var.attributes
    })) {
        ctx.errors.add(loc, "Variable already declared: " + var.name);
        return;
    }

    if (resolved_type && resolved_type->kind == TypeKind::Struct) {
        if (auto* sym = ctx.symbols.lookup(var.name)) {
            if (auto* vs = std::get_if<symb_t::VarSymbol>(&sym->data)) {
                seed_struct_field_defaults(ctx, *vs);
                // Full value initialization or explicit @init means the whole
                // struct object (all fields) is initialized.
                if (var.value || has_init || ctx.symbols.has_lifecycle(resolved_type)) {
                    mark_all_struct_fields_initialized(ctx, *vs);
                }
            }
        }
    }

    if (has_guard) {
        auto* sym = ctx.symbols.lookup(var.name);
        if (sym && std::holds_alternative<symb_t::VarSymbol>(sym->data)) {
            auto& vs = std::get<symb_t::VarSymbol>(sym->data);
            for (const auto& attr : var.attributes) {
                if (attr.name == "guard" && !attr.args.empty()) {
                    vs.guard_cond = attr.args[0];
                    break;
                }
            }
        }
    }

    if (var.value) {
        if (const auto* ie = std::get_if<ast::IntExpr>(&var.value->kind)) {
            auto* sym = ctx.symbols.lookup(var.name);
            if (sym && std::holds_alternative<symb_t::VarSymbol>(sym->data)) {
                auto& vs = std::get<symb_t::VarSymbol>(sym->data);
                vs.const_value = ie->value;
            }
        } else if (const auto* be = std::get_if<ast::BoolExpr>(&var.value->kind)) {
            auto* sym = ctx.symbols.lookup(var.name);
            if (sym && std::holds_alternative<symb_t::VarSymbol>(sym->data)) {
                auto& vs = std::get<symb_t::VarSymbol>(sym->data);
                vs.const_value = be->value ? 1 : 0;
            }
        } else if (const auto* ce = std::get_if<ast::CharExpr>(&var.value->kind)) {
            auto* sym = ctx.symbols.lookup(var.name);
            if (sym && std::holds_alternative<symb_t::VarSymbol>(sym->data)) {
                auto& vs = std::get<symb_t::VarSymbol>(sym->data);
                vs.const_value = ce->value;
            }
        }
    }
}

void SemanticAnalyzer::analyze_struct_decl(ast::StructDecl& str, const SourceLocation& loc) {
    std::unordered_set<std::string> seen;

    for (auto& value : str.fields) {
        if (auto* func = std::get_if<ast::FuncStmt>(&value)) {
            if (str.type_params.empty()) analyze_func(*func, loc);
            if (has_attr(func->attributes, "ctor") && has_attr(func->attributes, "dtor")) {
                ctx.errors.add(loc, "A method cannot be both @ctor and @dtor");
            }
            for (const auto& attr : func->attributes) {
                if (attr.name != "ctor" && attr.name != "dtor") continue;

                if (!str.type_params.empty()) analyze_attribute(attr, attrs::AttributeTarget::Function, loc);
                auto*& slot = attr.name == "ctor" ? str.ctor_func : str.dtor_func;
                const char* kind = attr.name == "ctor" ? "constructor" : "destructor";
                if (slot) {
                    ctx.errors.add(loc, "Struct '" + str.name + "' has multiple " + kind + " functions");
                    continue;
                }
                if (func->is_extern) {
                    ctx.errors.add(loc, "Struct " + std::string(kind) + " cannot be extern: " + str.name + "::" + func->name);
                    continue;
                }
                if (has_attr(func->attributes, "entry") || has_attr(func->attributes, "export")) {
                    ctx.errors.add(loc, "Lifecycle methods cannot be entry points or exports");
                    continue;
                }
                if (!func->body) {
                    ctx.errors.add(loc, "Struct " + std::string(kind) + " requires a body");
                    continue;
                }
                if (!func->type_params.empty()) {
                    ctx.errors.add(loc, "Struct " + std::string(kind) + " cannot be generic: " + str.name + "::" + func->name);
                    continue;
                }
                if (!func->args.empty()) {
                    ctx.errors.add(loc, "Struct " + std::string(kind) + " must have no args: " + str.name + "::" + func->name);
                    continue;
                }
                if (!func->return_type || func->return_type->kind != TypeKind::Void) {
                    ctx.errors.add(loc, "Struct " + std::string(kind) + " must return void: " + str.name + "::" + func->name);
                    continue;
                }
                slot = func;
            }
            continue;
        }

        if (!str.type_params.empty()) continue;
        const auto& field = std::get<ast::StructField>(value);

        if (!seen.insert(field.name).second) {
            ctx.errors.add(loc, "Duplicate field '" + field.name + "' in struct '" +
                                str.name + "'");
            return;
        }

        if (!field.type) {
            ctx.errors.add(loc, "Field missing type: " + field.name);
            return;
        }


        for (const auto& attr : field.attributes) {
            analyze_attribute(attr, attrs::AttributeTarget::Field, loc);
        }

        if (field.default_value) {
            apply_struct_init_expected(field.default_value, field.type);
            const ast::Type* dt = analyze_expr(field.default_value);
            if (!dt) {
                return;
            }

            AssignCheck chk = check_assignable_value(ctx, field.type, field.default_value);
            if (chk == AssignCheck::Reported) return;
            if (chk == AssignCheck::LiteralOutOfRange) {
                ctx.errors.add(field.default_value->loc,
                    literal_range_error("field default value for '" + field.name + "'", ctx, field.type, dt));
                return;
            }
            if (chk != AssignCheck::Ok) {
                ctx.errors.add(field.default_value->loc,
                    type_mismatch_error("field default value for '" + field.name + "'", ctx, field.type, dt));
                return;
            }
        }
    }
}

void SemanticAnalyzer::analyze_enum_decl(const ast::EnumDecl& enm, const SourceLocation& loc) {
    // Enum variants are already declared as VarSymbols in collect_declarations.
    // Here we just validate: variants must be valid identifiers.
    if (enm.variants.empty()) {
        ctx.errors.add(loc, "Enum must have at least one variant: " + enm.name);
        return;
    }
}

void SemanticAnalyzer::analyze_namespace_stmt(const ast::NamespaceStmt& stmt) {
    NamespaceGuard guard(ctx.symbols, stmt.name);

    ++namespace_depth;
    if (stmt.body) {
        analyze_block(stmt.body);
    }
    --namespace_depth;
}

void SemanticAnalyzer::analyze_expr_stmt(const ast::ExprStmt& expr) {
    if (expr.expr) {
        analyze_expr(expr.expr);
    }
}

void SemanticAnalyzer::analyze_return(const ast::ReturnStmt& ret, const SourceLocation& loc) {
    apply_struct_init_expected(ret.value, current_function_return_type);
    // Returning consumes owners on this path only.
    const auto mark = moved.size();
    move_scope = function_scope;
    const ast::Type* value_type = ret.value
        ? analyze_expr(ret.value, true)
        : ctx.types.get_builtin(TypeKind::Void);
    moved.resize(mark);

    if (!current_function_return_type) {
        ctx.errors.add(ret.value ? ret.value->loc : loc, "Return outside function");
        return;
    }

    if (!value_type) return;
    if (!ret.value && current_function_return_type->kind != TypeKind::Void) {
        ctx.errors.add(loc, "Non-void return requires a value");
        return;
    }

    if (ret.value) {
        AssignCheck chk = check_assignable_value(ctx, current_function_return_type, ret.value);
        if (chk == AssignCheck::Reported) return;
        if (chk == AssignCheck::LiteralOutOfRange)
            ctx.errors.add(ret.value->loc, literal_range_error("return type", ctx, current_function_return_type, value_type));
        else if (chk != AssignCheck::Ok)
            ctx.errors.add(ret.value->loc, type_mismatch_error("return type", ctx, current_function_return_type, value_type));
        if (chk != AssignCheck::Ok) return;
    }
}

void SemanticAnalyzer::analyze_break(const ast::BreakStmt&, const SourceLocation& loc) {
    if (break_depth == 0) {
        ctx.errors.add(loc, "'break' must be inside a loop or switch");
    }
}

void SemanticAnalyzer::analyze_continue(const ast::ContinueStmt&, const SourceLocation& loc) {
    if (loop_depth == 0) {
        ctx.errors.add(loc, "'continue' must be inside a loop");
    }
}

void SemanticAnalyzer::analyze_func(const ast::FuncStmt& func, const SourceLocation& loc) {
    // Functions declared inside a struct carry the owning struct's name.
    // Resolve the struct and make sure this function is actually bound to it.
    const symb_t::StructSymbol* method_sym = nullptr;
    if (func.struct_name) {
        auto* sym = lookup_struct(ctx, func.struct_name);
        if (!sym) {
            ctx.errors.add(loc, "Unknown struct: " + std::string(func.struct_name));
            return;
        }
        auto* ss = std::get_if<symb_t::StructSymbol>(&sym->data);
        if (!ss) {
            ctx.errors.add(loc, "Invalid struct symbol: " + std::string(func.struct_name));
            return;
        }
        method_sym = ss;
        if (std::find(ss->method_names.begin(), ss->method_names.end(), func.name)
                == ss->method_names.end()) {
            ctx.errors.add(loc, "Struct '" + std::string(func.struct_name)
                + "' has no method '" + func.name + "'");
            return;
        }
    }

    if (func.is_extern && func.body) {
        ctx.errors.add(loc, "Extern function cannot have a body: " + func.name);
        return;
    }

    for (const auto& attr : func.attributes) {
        analyze_attribute(attr, attrs::AttributeTarget::Function, loc);
        if (!func.struct_name && (attr.name == "ctor" || attr.name == "dtor")) {
            ctx.errors.add(loc, "@" + attr.name + " requires a struct method");
        }
    }

    for (const auto& attr : func.attributes) {
        if (attr.name == "syscall") {
            if (!func.is_extern) {
                ctx.errors.add(loc, "@syscall can only be used on extern functions: " + func.name);
                return;
            }
            const auto* num = std::get_if<ast::IntExpr>(&attr.args[0]->kind);
            if (!num) {
                ctx.errors.add(loc, "@syscall argument must be an integer literal: " + func.name);
                return;
            }
            if (num->value < 0) {
                ctx.errors.add(loc, "@syscall number must be non-negative: " + func.name);
                return;
            }
            // Targets with a restricted ABI surface (e.g. ZeroPoint and SUPER OS)
            // reject anything outside it so undefined syscalls never reach the kernel.
            if (!ctx.target->validate_syscall(static_cast<uint64_t>(num->value))) {
                ctx.errors.add(loc, "@syscall(" + std::to_string(num->value) +
                               ") is not part of the " + ctx.target->syscall_abi_name() + " ABI " +
                               "(" + ctx.target->syscall_surface() + "): " + func.name);
                return;
            }
        }
        if (attr.name == "import") {
            if (!func.is_extern) {
                ctx.errors.add(loc, "@import can only be used on extern functions: " + func.name);
                return;
            }
            for (const auto* arg : attr.args) {
                if (!std::get_if<ast::StringExpr>(&arg->kind)) {
                    ctx.errors.add(arg->loc, "@import arguments must be string literals: " + func.name);
                    return;
                }
            }
        }
    }

    if (!func.return_type) {
        ctx.errors.add(loc, "Function missing return type: " + func.name);
        return;
    }

    for (const auto& arg : func.args) {
        if (!arg.type) {
            ctx.errors.add(loc, "Function argument missing type: " + arg.name);
            return;
        }
    }

    // Generic functions: register only, body is analyzed at instantiation
    if (!func.type_params.empty()) {
        return;
    }

    prepare_lifecycle(func.return_type, loc);
    if (func.is_extern && ctx.symbols.has_lifecycle(func.return_type, true))
        ctx.errors.add(loc, "Extern functions cannot return owning struct values");
    for (const auto& arg : func.args) {
        prepare_lifecycle(arg.type, loc);
        if (func.is_extern && ctx.symbols.has_lifecycle(arg.type, true))
            ctx.errors.add(loc, "Extern functions cannot take owning struct values");
    }
    if (!func.body) return;

    const ast::Type* prev_return_type = current_function_return_type;
    current_function_return_type = func.return_type;

    const std::string saved_function_name = std::move(current_function_name);
    current_function_name = func.struct_name
        ? std::string(func.struct_name) + "::" + func.name
        : func.name;

    const std::string saved_method_struct = std::move(current_method_struct);
    const symb_t::StructSymbol* saved_method_sym = current_method_sym;
    current_method_struct = func.struct_name ? std::string(func.struct_name) : std::string();
    current_method_sym = func.struct_name ? method_sym : nullptr;

    ScopeGuard scope(ctx.symbols);

    if (func.struct_name) {
        const ast::Type* struct_ty = canonicalize_struct_type(ctx.types.get_struct(current_method_struct));
        const ast::Type* this_ty = ctx.types.get_pointer(struct_ty);

        ctx.symbols.declare_symbol("this", symb_t::Symbol{
            "this",
            symb_t::VarSymbol{ this_ty, true, true },
            {}
        });
    }

    for (const auto& arg : func.args) {
        if (!ctx.symbols.declare(arg)) {
            ctx.errors.add(loc, "Duplicate function argument: " + arg.name);
            current_function_name = saved_function_name;
            current_function_return_type = prev_return_type;
            current_method_struct = saved_method_struct;
            current_method_sym = saved_method_sym;
            return;
        }
    }

    // Declare implicit 'out' variable for struct-returning functions
    if (func.return_type && func.return_type->kind == TypeKind::Struct) {
        ast::VarDecl out_var;
        out_var.name = "out";
        out_var.type = func.return_type;
        out_var.is_mut = true;
        out_var.value = nullptr;
        out_var.attributes = {};
        if (!ctx.symbols.declare(out_var)) {
            ctx.errors.add(loc, "Failed to declare implicit 'out' variable");
            current_function_name = saved_function_name;
            current_function_return_type = prev_return_type;
            current_method_struct = saved_method_struct;
            current_method_sym = saved_method_sym;
            return;
        }
        // Treat 'out' container as initialized so fields can be assigned/read
        // individually and `return out;` remains valid; per-field init is
        // tracked separately (seeded from defaults/init markers).
        if (auto* out_sym = ctx.symbols.lookup("out")) {
            if (auto* vs = std::get_if<symb_t::VarSymbol>(&out_sym->data)) {
                vs->is_initialized = true;
                seed_struct_field_defaults(ctx, *vs);
            }
        }
    }

    const auto saved_function_scope = function_scope;
    const auto saved_move_scope = move_scope;
    const auto mark = moved.size();
    function_scope = ctx.symbols.scope_depth();
    move_scope = function_scope;
    analyze_block(func.body);
    moved.resize(mark);
    function_scope = saved_function_scope;
    move_scope = saved_move_scope;

    if (func.return_type->kind != TypeKind::Void && !block_terminates(func.body)) {
        SourceLocation missing_return_loc = loc;
        if (missing_return_loc.line <= 0 && !func.body->stmts.empty()) {
            missing_return_loc = func.body->stmts.front()->loc;
        }
        ctx.errors.add(missing_return_loc, "Missing return in non-void function: " + func.name);
    }

    current_function_return_type = prev_return_type;
    current_function_name = saved_function_name;
    current_method_struct = saved_method_struct;
    current_method_sym = saved_method_sym;
}

void SemanticAnalyzer::analyze_if(const ast::IfStmt& stmt) {
    check_condition(stmt.condition, "if");

    if (stmt.then_block) {
        analyze_block(stmt.then_block);
    }

    if (stmt.else_if) {
        analyze_else_if(*stmt.else_if);
    }

    if (stmt.else_block) {
        analyze_block(stmt.else_block);
    }
}

void SemanticAnalyzer::analyze_else_if(const ast::ElseIfStmt& stmt) {
    check_condition(stmt.condition, "if");

    if (stmt.then_block) {
        analyze_block(stmt.then_block);
    }

    if (stmt.next) {
        analyze_else_if(*stmt.next);
    }

    if (stmt.else_block) {
        analyze_block(stmt.else_block);
    }
}

void SemanticAnalyzer::analyze_while(const ast::WhileStmt& stmt) {
    check_condition(stmt.condition, "while");

    ++loop_depth;
    ++break_depth;
    if (stmt.body) {
        analyze_block(stmt.body);
    }
    --loop_depth;
    --break_depth;

    if (stmt.for_step) {
        analyze_expr(stmt.for_step);
    }
}

void SemanticAnalyzer::check_condition(const ast::Expr* condition, const std::string& what) {
    if (!condition) return;

    const ast::Type* cond_type = analyze_expr(const_cast<ast::Expr*>(condition));
    if (!cond_type) return;

    if (cond_type->kind != TypeKind::Bool) {
        ctx.errors.add(condition->loc, type_mismatch_error(what + " condition", ctx,
                                                           ctx.types.get_builtin(TypeKind::Bool), cond_type));
    }
}

void SemanticAnalyzer::analyze_switch(ast::SwitchStmt& stmt, const SourceLocation& loc) {
    if (!stmt.condition) {
        ctx.errors.add(loc, "Switch statement missing condition");
        return;
    }

    const ast::Type* cond_type = analyze_expr(stmt.condition);
    if (!cond_type) return;

    auto is_switchable = [](TypeKind k) {
        return k == TypeKind::Enum ||
               (k >= TypeKind::Bool && k <= TypeKind::U64);
    };
    if (!is_switchable(cond_type->kind)) {
        ctx.errors.add(stmt.condition->loc, "Switch expression must be an integer, bool, or char type");
        return;
    }

    std::unordered_set<int64_t> seen_values;

    ++break_depth;

    for (auto& cs : stmt.cases) {
        if (cs.values.empty()) {
            ctx.errors.add(loc, "Case is missing a value");
            continue;
        }

        cs.const_values.clear();

        for (auto* v : cs.values) {
            if (!v) {
                ctx.errors.add(loc, "Case is missing a value");
                cs.const_values.push_back(std::nullopt);
                continue;
            }

            const ast::Type* case_type = analyze_expr(v);
            if (case_type && !is_switchable(case_type->kind)) {
                ctx.errors.add(v->loc, "Case value must be an integer, bool, or char constant");
            }
            AssignCheck chk = check_assignable_value(ctx, cond_type, v);
            if (chk == AssignCheck::LiteralOutOfRange)
                ctx.errors.add(v->loc, literal_range_error("switch case", ctx, cond_type, case_type));
            else if (chk == AssignCheck::Mismatch)
                ctx.errors.add(v->loc, type_mismatch_error("switch case", ctx, cond_type, case_type));

            // A mutable variable is not a compile-time constant
            bool is_mutable_var = false;
            if (const auto* ve = std::get_if<ast::VarExpr>(&v->kind)) {
                if (auto* sym = ctx.symbols.lookup(ve->name)) {
                    if (auto* vs = std::get_if<symb_t::VarSymbol>(&sym->data)) {
                        is_mutable_var = vs->is_mut;
                    }
                }
            }

            std::optional<int64_t> cv = is_mutable_var ? std::nullopt : try_eval_const(v);
            if (!cv) {
                ctx.errors.add(v->loc, "Case value must be a compile-time constant");
            } else {
                if (!seen_values.insert(*cv).second) {
                    ctx.errors.add(v->loc, "Duplicate case value: " + std::to_string(*cv));
                }
            }
            cs.const_values.push_back(cv);
        }

        if (cs.body) {
            analyze_block(cs.body);
        }
    }

    if (stmt.default_block) {
        analyze_block(stmt.default_block);
    }

    --break_depth;
}

void SemanticAnalyzer::analyze_region(const ast::RegionStmt& reg) {
    bool prev = is_in_region;
    is_in_region = true;

    {
        ScopeGuard scope(ctx.symbols);
        if (reg.body) {
            analyze_block(reg.body);
        }
    }

    is_in_region = prev;
}
void SemanticAnalyzer::analyze_dynamic_stmt(ast::DynamicStmt& d, const SourceLocation& loc) {
    if (!d.body) {
        ctx.errors.add(loc, "Dynamic construct without a body");
        return;
    }

    if (dynamic_depth > 0) {
        ctx.errors.add(loc, "Nested dynamic constructs are not allowed");
        return;
    }
    if (namespace_depth > 0 || current_function_return_type != nullptr) {
        ctx.errors.add(loc, "Dynamic constructs are only allowed at the top level of a module");
        return;
    }

    ++dynamic_depth;
    for (auto* s : d.body->stmts) {
        if (!s) continue;

        if (auto* var = std::get_if<ast::VarDecl>(&s->kind)) {
            // Buffer declarations inside the dynamic body are analyzed as
            // module-level declarations (they become program globals via the
            // DynamicStmt visitor in IRGenerator::collect_globals_in_stmts).
            analyze_var_decl(*var, s->loc);
        } else if (std::holds_alternative<ast::DynamicStmt>(s->kind)) {
            ctx.errors.add(s->loc, "Nested dynamic constructs are not allowed");
        } else if (auto* func = std::get_if<ast::FuncStmt>(&s->kind)) {
            analyze_func(*func, s->loc);

            for (const auto& attr : func->attributes) {
                if ((attr.name == "onbegin" || attr.name == "onend") &&
                    (!func->body || !func->args.empty() || !func->type_params.empty() ||
                     func->return_type->kind != TypeKind::Void)) {
                    ctx.errors.add(s->loc, "Dynamic hooks require a void body and no parameters");
                }
                if (attr.name == "onbegin") {
                    if (d.on_begin_func) {
                        ctx.errors.add(s->loc, "Dynamic construct has multiple @onbegin functions");
                    } else {
                        d.on_begin_func = func;
                    }
                } else if (attr.name == "onend") {
                    if (d.on_end_func) {
                        ctx.errors.add(s->loc, "Dynamic construct has multiple @onend functions");
                    } else {
                        d.on_end_func = func;
                    }
                }
            }
        }
    }
    --dynamic_depth;

    if (!d.on_begin_func) {
        ctx.errors.add(loc, "Dynamic construct requires an @onbegin function");
    }
    if (!d.on_end_func) {
        ctx.errors.add(loc, "Dynamic construct requires an @onend function");
    }
}

void SemanticAnalyzer::analyze_using(const ast::UsingStmt& us, const SourceLocation& loc) {
    auto* ns = ctx.symbols.resolve_namespace(us.path);
    if (!ns) {
        ctx.errors.add(loc, "Namespace not found: " + support::join_namespace(us.path));
        return;
    }

    for (const auto& [name, sym] : ns->symbols) {
        ctx.symbols.declare_symbol(name, *sym, true);
    }

    // Copy generic function definitions from the imported namespace
    std::string ns_prefix = support::join_namespace(us.path) + "::";
    for (const auto& [key, def] : ctx.types.get_all_generic_funcs()) {
        if (key.starts_with(ns_prefix) && key.size() > ns_prefix.size()) {
            std::string short_name = key.substr(ns_prefix.size());
            if (!ctx.types.get_generic_func(short_name)) {
                ctx.types.register_generic_func(short_name, def);
            }
        }
    }
}

void SemanticAnalyzer::check_visibility(const symb_t::Symbol& sym, const std::string& context, const SourceLocation& loc) {
    check_visibility(sym, sym.attributes, context, loc);
}

void SemanticAnalyzer::check_visibility(const symb_t::Symbol& sym, const std::vector<ast::Attribute>& attrs, const std::string& context, const SourceLocation& loc) {
    if (has_attr(attrs, "private") && sym.owning_module != module_namespace) {
        ctx.errors.add(loc, "Cannot access private symbol '" + sym.name + "' from " + context);
        return;
    }
}

void SemanticAnalyzer::analyze_attribute(const ast::Attribute& attr, const attrs::AttributeTarget target,
                                         const SourceLocation& loc) {
	auto* it = find_attr(attr.name);

	if(it == nullptr){
		ctx.errors.add(loc, "Attribute: '@" + attr.name + "' not found");
		return;
	}
	if(!has_flag(it->targets, target)){
		ctx.errors.add(loc, "Attribute: '@" + attr.name + "' has incorrect targets: " + attr_target_to_string(target)
				+ ". Expected: " + attr_target_to_string(it->targets));
		return;
	}

	if(attr.args.size() > it->max_args){
		ctx.errors.add(loc, "Expected '" + std::to_string(it->max_args)
                                  + "' count of args for '@" + attr.name + "' attribute."
                                  + "Got: '" + std::to_string(attr.args.size()) );
		return;
	}
	else if(attr.args.size() < it->min_args){
		ctx.errors.add(loc, "Expected '" + std::to_string(it->min_args)
				+ "' count of args for '@" + attr.name + "' attribute."
				+ "Got: '" + std::to_string(attr.args.size()) );
		return;
	}
}

const ast::Type* SemanticAnalyzer::analyze_expr(ast::Expr* expr, bool allow_move) {
    if (!expr) return nullptr;
    if (!allow_move && ast::move_source(expr)) {
        ctx.errors.add(expr->loc, "move requires an owning destination");
        return nullptr;
    }

    ErrorLocationScope location_scope(ctx.errors, expr->loc);

    const ast::Type* ty = std::visit(overloaded{
        [&](const ast::IntExpr& n) -> const ast::Type* {
            const IntLiteralInfo lit{
                static_cast<uint64_t>(n.value), n.is_unsigned
            };

            if (n.suffix != ast::TypeKind::Count) {
                const ast::Type* suffix_type = ctx.types.get_builtin(n.suffix);
                if (!int_literal_fits(lit, n.suffix)) {
                    ctx.errors.add(expr->loc, "Literal value does not fit in '" +
                                              suffix_type->to_string(ctx) + "'");
                    return nullptr;
                }
                return suffix_type;
            }

            // Unsuffixed literals above INT64_MAX default to u64 instead of
            // silently wrapping to a negative i64.
            if (n.is_unsigned) return ctx.types.get_builtin(TypeKind::U64);

            if (n.value >= INT32_MIN && n.value <= INT32_MAX) {
                return ctx.types.get_builtin(TypeKind::I32);
            }
            return ctx.types.get_builtin(TypeKind::I64);
        },
        [&](const ast::BoolExpr&) -> const ast::Type* {
            return ctx.types.get_builtin(TypeKind::Bool);
        },
        [&](const ast::NullPtrExpr&) -> const ast::Type* {
            return ctx.types.get_builtin(TypeKind::NullPtr);
        },
        [&](const ast::FloatExpr&) -> const ast::Type* {
            return ctx.types.get_builtin(TypeKind::F64);
        },
        [&](const ast::StringExpr&) -> const ast::Type* {
            return ctx.types.get_pointer(ctx.types.get_builtin(TypeKind::U8));
        },
        [&](const ast::CharExpr&) -> const ast::Type* {
            return ctx.types.get_builtin(TypeKind::U8);
        },
        [&](const ast::VarExpr& n) -> const ast::Type* {
            return analyze_var(n, expr);
        },
        [&](const ast::AssignExpr& n) -> const ast::Type* {
            return analyze_assign(n, expr->loc);
        },
        [&](const ast::BinaryExpr& n) -> const ast::Type* {
            return analyze_binary(n, expr);
        },
        [&](const ast::UnaryExpr& n) -> const ast::Type* {
            return analyze_unary(n, expr->loc);
        },
        [&](const ast::CallExpr& n) -> const ast::Type* {
            return analyze_call(n, expr->loc);
        },
        [&](const ast::FieldExpr& n) -> const ast::Type* {
            return analyze_field(n, expr->loc);
        },
        [&](const ast::NamespaceExpr& n) -> const ast::Type* {
            return analyze_namespace(n, expr->loc);
        },
        [&](const ast::CastExpr& n) -> const ast::Type*{
            return analyze_cast(n, expr->loc);
        },
        [&](const ast::TypeExpr& n) -> const ast::Type* {
            ctx.errors.add(expr->loc, "Type used as value: " +
                                      (n.type ? n.type->to_string(ctx) : std::string("unknown")));
            return nullptr;
        },
        [&](const ast::IndexExpr& n) -> const ast::Type* {
            return analyze_index(n, expr->loc);
        },
        [&](const ast::StructInitExpr& n) -> const ast::Type* {
            return analyze_struct_init(n, expr->loc);
        },
        [&](const ast::SizeofExpr& n) -> const ast::Type* {
            return analyze_sizeof(n, expr->loc);
        },
        [&](const ast::ShiftExpr& n) -> const ast::Type* {
            return analyze_shift(n, expr);
        },
        [&](const auto&) -> const ast::Type* {
            ctx.errors.add(expr->loc, "Unsupported expression node in semantic analysis");
            return nullptr;
        }
    }, expr->kind);

    if (ty) {
        expr->resolved_type = ty;
    }
    if(expr->is_comptime && ty){
        comptime::Evaluator(ctx).evaluate_and_substitute(expr);
    }
    return ty;
}

bool SemanticAnalyzer::check_live(const symb_t::Symbol& symbol, const SourceLocation& loc) {
    if (std::find(moved.begin(), moved.end(), &symbol) == moved.end()) return true;
    ctx.errors.add(loc, "Use after ownership transfer: " + symbol.name);
    return false;
}

const ast::Type* SemanticAnalyzer::analyze_var(const ast::VarExpr& var, const ast::Expr* expr) {
    auto* sym = ctx.symbols.lookup(var.name);

    if (!sym) {
        // Inside a method body the struct's fields are implicitly in scope.
        if (const ast::Type* field_type = method_field_type(var.name)) {
            return field_type;
        }
        if (var.name == "this") {
            ctx.errors.add(expr->loc, "Cannot use 'this' outside of a method");
        } else {
            ctx.errors.add(expr->loc, "Undefined variable: " + var.name);
        }
        return nullptr;
    }

    check_visibility(*sym, module_namespace.empty() ? "::" : support::join_namespace(module_namespace),
                     expr->loc);

    const ast::Type* type = symbol_type(*sym);
    if (!type) {
        ctx.errors.add(expr->loc, "Symbol is not a value: " + var.name);
        return nullptr;
    }

    if (!check_live(*sym, expr->loc)) return nullptr;
    if (!symbol_is_initialized(*sym)) {
        ctx.errors.add(expr->loc, "Use of uninitialized variable: " + var.name);
        return nullptr;
    }

    return type;
}

const ast::Type* SemanticAnalyzer::method_field_type(const std::string& name) const {
    if (!current_method_sym) {
        return nullptr;
    }
    for (size_t i = 0; i < current_method_sym->field_names.size(); ++i) {
        if (current_method_sym->field_names[i] == name) {
            return current_method_sym->field_types[i];
        }
    }
    return nullptr;
}

void SemanticAnalyzer::prepare_lifecycle(const ast::Type* type, const SourceLocation& loc) {
    std::unordered_set<const ast::Type*> active;
    auto visit = [&](auto&& self, const ast::Type* t) -> void {
        if (!t || t->kind != TypeKind::Struct) return;
        if (!active.insert(t).second) {
            ctx.errors.add(loc, "Recursive inline field in " + t->struct_name);
            return;
        }
        if (!t->type_args.empty()) ensure_generic_struct_instantiated(t);
        if (auto* ss = ctx.symbols.struct_info(t)) {
            for (auto* field : ss->field_types) self(self, field);
        }
        active.erase(t);
    };
    visit(visit, type);
}

void SemanticAnalyzer::ensure_generic_struct_instantiated(
    const ast::Type* struct_type, const std::string& method
) {
    if (!struct_type || struct_type->kind != TypeKind::Struct) {
        return;
    }
    if (struct_type->type_args.empty()) {
        return;
    }

    const std::string& mangled = struct_type->struct_name;
    std::string base;
    if (!ctx.types.is_mangled_name(mangled, base)) {
        return;
    }
    const auto* def = ctx.types.get_generic_struct(base);
    if (!def) {
        return;
    }

    if (ctx.instantiated_generic_methods.count(mangled + "::" + method)) return;
    if (!method.empty()) {
        instantiate_generic_methods(mangled, struct_type->type_args, method, def);
        return;
    }
    if (!ctx.types.try_instantiate(mangled, struct_type->type_args)) {
        return;
    }

    const auto* fields = ctx.types.get_struct_fields(mangled);
    if (!fields) {
        return;
    }
    const auto* field_attrs = ctx.types.get_struct_field_attrs(mangled);
    ctx.symbols.declare_struct_global(
        mangled, *fields, {},
        field_attrs ? *field_attrs : std::vector<std::vector<ast::Attribute>>{}
    );

    instantiate_generic_methods(mangled, struct_type->type_args, method, def);
}

void SemanticAnalyzer::instantiate_generic_methods(
    const std::string& struct_name,
    const std::vector<const Type*>& type_args,
    const std::string& requested,
    const types::GenericStructDef* def
) {
    if (!def || def->methods.empty()) return;
    if (!ctx.instantiated_generic_methods.insert(struct_name + "::" + requested).second) return;

    // Substitution map: generic param -> concrete type arg. Canonicalize each
    // arg so struct types are qualified the same way declaration types are.
    std::unordered_map<std::string, const Type*> subst;
    for (size_t i = 0; i < def->params.size() && i < type_args.size(); ++i) {
        subst[def->params[i]] = canonicalize_struct_type(type_args[i]);
    }

    auto qualify_struct = [&](const Type* type) -> const Type* {
        if (!type) return nullptr;
        return canonicalize_struct_type(ctx.types.substitute_type(type, subst));
    };

    std::vector<ast::FuncStmt> concrete_methods;
    for (const auto& method : def->methods) {
        // Generic methods (with their own type params) are not supported.
        if (!method.type_params.empty() || !method.body) {
            continue;
        }

        auto* ss = ctx.symbols.struct_info(ctx.types.get_struct(struct_name));
        if (ss && requested.empty()) {
            ss->method_names.push_back(method.name);
            if (has_attr(method.attributes, "ctor")) ss->ctor_method = method.name;
            if (has_attr(method.attributes, "dtor")) ss->dtor_method = method.name;
        }
        // Instantiating the hooks must not force unused copying methods.
        if (requested.empty()) {
            if (!has_attr(method.attributes, "ctor") && !has_attr(method.attributes, "dtor")) continue;
            ctx.instantiated_generic_methods.insert(struct_name + "::" + method.name);
        } else if (method.name != requested) {
            continue;
        }

        std::vector<std::string> mpath = support::split_path(struct_name);
        mpath.back() = mpath.back() + "::" + method.name;
        std::vector<std::string> ns_path(mpath.begin(), mpath.end() - 1);

        std::vector<const Type*> arg_types;
        for (const auto& arg : method.args) {
            arg_types.push_back(qualify_struct(arg.type));
        }
        const Type* ret = qualify_struct(method.return_type);

        symb_t::FuncOverload ov;
        ov.arg_types = arg_types;
        ov.return_type = ret;
        ov.is_extern = false;
        ov.is_defined = true;
        ov.is_entry = false;
        ov.func_decl = &method;
        ov.attributes = method.attributes;
        symb_t::FuncSymbol fs{{std::move(ov)}};
        ctx.symbols.declare_symbol_in_namespace(
            ns_path, mpath.back(), symb_t::Symbol{ mpath.back(), std::move(fs), method.attributes }
        );
        if (auto* ns = ctx.symbols.resolve_namespace(ns_path)) {
            auto it = ns->symbols.find(mpath.back());
            if (it != ns->symbols.end()) mark_overloaded_function(ctx, *it->second, mpath);
        }

        // Build the concrete FuncStmt for body analysis and IR generation.
        // The name is the bare method name (analyze_func verifies it against
        // the struct's method_names); IR gen keys it as <struct>::<name>.
        ast::FuncStmt cf;
        cf.name = method.name;
        cf.args = method.args;
        for (auto& arg : cf.args) {
            arg.type = qualify_struct(arg.type);
        }
        cf.return_type = ret;
        cf.type_params = {};
        cf.is_extern = false;
        cf.is_forward = false;
        cf.is_entry = false;
        auto* struct_name_str = memory::make<std::string>(ctx.ast_arena, struct_name);
        cf.struct_name = struct_name_str->c_str();
        cf.has_body = method.body != nullptr;
        cf.body = method.body;
        cf.attributes = method.attributes;

        concrete_methods.push_back(std::move(cf));
    }

    for (auto& cf : concrete_methods) {
        if (cf.body) {
            auto* prev_subst = current_type_subst;
            current_type_subst = &subst;
            auto* saved_ns = ctx.symbols.get_current_namespace();
            ctx.symbols.set_current_namespace(ctx.symbols.create_namespace_path(def->module_namespace));
            analyze_func(cf);
            ctx.symbols.set_current_namespace(saved_ns);
            current_type_subst = prev_subst;
        }

        ctx.generic_instantiations.push_back(decltype(ctx.generic_instantiations)::value_type{
            std::move(cf),
            def->module_namespace,
            subst
        });
    }
}


const ast::Type* SemanticAnalyzer::analyze_method_call(const ast::CallExpr& call,
                                                       const std::string& struct_name,
                                                       const std::string& method_name,
                                                       const SourceLocation& loc) {
    ensure_generic_struct_instantiated(ctx.types.get_struct(struct_name), method_name);
    // `struct_name` may be module-canonicalized. Method symbols live in the
    // struct's module namespace under "<struct>::<method>", so resolve the
    // qualified path with the method name appended to the last component.
    std::vector<std::string> path = support::split_path(struct_name);
    path.back() = path.back() + "::" + method_name;
    std::string qualified = support::join_namespace(path);

    auto* sym = resolve_qualified(ctx.symbols, path);
    if (!sym) {
        ctx.errors.add(loc, "Struct '" + struct_name + "' has no method '" + method_name + "'");
        return nullptr;
    }

    auto* fs = std::get_if<symb_t::FuncSymbol>(&sym->data);
    if (!fs || fs->overloads.empty()) {
        ctx.errors.add(loc, "Callee is not a function: " + qualified);
        return nullptr;
    }

    const symb_t::FuncOverload* ov = nullptr;
    std::vector<const Type*> arg_types(call.args.size(), nullptr);
    std::vector<bool> deferred(call.args.size(), false);

    if (fs->overloads.size() == 1) {
        ov = &fs->overloads.front();
        if (ov->arg_types.size() != call.args.size()) {
            ctx.errors.add(loc, "Argument count mismatch in method call to '" + qualified +
                                "': expected " + std::to_string(ov->arg_types.size()) +
                                ", got " + std::to_string(call.args.size()));
            return nullptr;
        }
        for (size_t i = 0; i < call.args.size(); ++i) {
            apply_struct_init_expected(call.args[i], ov->arg_types[i]);
            arg_types[i] = call.args[i] ? analyze_expr(call.args[i], true) : nullptr;
            if (!arg_types[i]) return nullptr;
        }
    } else {
        for (size_t i = 0; i < call.args.size(); ++i) {
            deferred[i] = inference_is_deferred(call.args[i]);
            if (deferred[i]) continue;
            arg_types[i] = call.args[i] ? analyze_expr(call.args[i], true) : nullptr;
            if (!arg_types[i]) return nullptr;
        }

        ov = select_overload(*fs, arg_types, deferred, call, ctx, qualified, loc);
        if (!ov) return nullptr;

        for (size_t i = 0; i < call.args.size(); ++i) {
            if (!deferred[i]) continue;
            apply_struct_init_expected(call.args[i], ov->arg_types[i]);
            arg_types[i] = call.args[i] ? analyze_expr(call.args[i], true) : nullptr;
            if (!arg_types[i]) return nullptr;
        }
    }

    if (has_attr(ov->attributes, "ctor") || has_attr(ov->attributes, "dtor")) {
        ctx.errors.add(loc, "Lifecycle methods cannot be called explicitly");
        return nullptr;
    }
    check_visibility(*sym, ov->attributes,
                     module_namespace.empty() ? "::" : support::join_namespace(module_namespace),
                     loc);

    if (fs->overloads.size() > 1) {
        const std::string qname = canonical_symbol_qname(*sym, path);
        const std::string ir_name = overload_ir_name(ctx, *ov, qname);
        record_overload_choice(ctx, current_function_name, call, ir_name);
    }

    // The receiver is implicit; arg_types holds only the explicit arguments.
    for (size_t i = 0; i < call.args.size(); ++i) {
        ast::Expr* arg = call.args[i];
        check_arg_guard(arg, qualified);

        AssignCheck chk = check_assignable_value(ctx, ov->arg_types[i], arg);
        const std::string context = "argument " + std::to_string(i + 1) +
                                    " in method call to '" + qualified + "'";
        if (chk == AssignCheck::Reported) return nullptr;
        const SourceLocation arg_loc = arg ? arg->loc : loc;
        if (chk == AssignCheck::LiteralOutOfRange)
            ctx.errors.add(arg_loc, literal_range_error(context, ctx, ov->arg_types[i], arg_types[i]));
        else if (chk != AssignCheck::Ok)
            ctx.errors.add(arg_loc, type_mismatch_error(context, ctx, ov->arg_types[i], arg_types[i]));
        if (chk != AssignCheck::Ok) return nullptr;
    }

    return ov->return_type;
}

const ast::Type* SemanticAnalyzer::resolve_lvalue(ast::Expr* expr, const SourceLocation& loc) {
    if (!expr) {
        ctx.errors.add(loc, "Invalid lvalue");
        return nullptr;
    }

    if (const auto* var = std::get_if<ast::VarExpr>(&expr->kind)) {
        auto* sym = ctx.symbols.lookup(var->name);
        if (!sym) {
            // Inside a method body the struct's fields are implicitly in scope.
            if (const ast::Type* field_type = method_field_type(var->name)) {
                expr->resolved_type = field_type;
                return field_type;
            }
            // Check for implicit 'out' struct field access
            if (current_function_return_type && current_function_return_type->kind == TypeKind::Struct) {
                if (!current_function_return_type->type_args.empty()) {
                    ctx.types.try_instantiate(current_function_return_type->struct_name, current_function_return_type->type_args);
                }
                const ast::Type* field_type = ctx.types.get_field_type(current_function_return_type->struct_name, var->name);
                if (field_type) {
                    expr->resolved_type = field_type;
                    return field_type;
                }
            }
            if (var->name == "this") {
                ctx.errors.add(loc, "Cannot use 'this' outside of a method");
            } else {
                ctx.errors.add(loc, "Undefined variable: " + var->name);
            }
            return nullptr;
        }

        check_visibility(*sym, module_namespace.empty() ? "::" : support::join_namespace(module_namespace),
                         loc);

        if (!check_live(*sym, loc)) return nullptr;
        if (!symbol_is_mutable(*sym)) {
            ctx.errors.add(loc, "Cannot assign to immutable variable: " + var->name);
            return nullptr;
        }

        const ast::Type* lvalue_type = symbol_type(*sym);
        expr->resolved_type = lvalue_type;
        return lvalue_type;
    }

    if (const auto* field = std::get_if<ast::FieldExpr>(&expr->kind)) {
        const ast::Type* base_type = resolve_lvalue(field->base, expr->loc);
        if (!base_type) return nullptr;

        const ast::Type* field_type = resolve_struct_field(ctx, base_type, field->field,
                                                           module_namespace, expr->loc);
        expr->resolved_type = field_type;
        return field_type;
    }

    if (const auto* index = std::get_if<ast::IndexExpr>(&expr->kind)) {
        const ast::Type* base_type = analyze_expr(index->base);
        if (!base_type) return nullptr;

        // Auto-deref references
        if (base_type->kind == TypeKind::Reference && base_type->pointed) {
            base_type = base_type->pointed;
        }

        if (base_type->kind != TypeKind::Pointer) {
            ctx.errors.add(expr->loc, "Cannot index non-pointer type '" +
                                      base_type->to_string(ctx) + "'");
            return nullptr;
        }

        const ast::Type* elem_type = base_type->pointed;
        if (!elem_type) {
            ctx.errors.add(expr->loc, "Invalid pointer target");
            return nullptr;
        }

        const ast::Type* index_type = analyze_expr(index->index);
        if (!index_type) return nullptr;

        if (index_type->kind == TypeKind::Void) {
            ctx.errors.add(index->index->loc, "Index must be an integer, got '" +
                                              index_type->to_string(ctx) + "'");
            return nullptr;
        }

        return elem_type;
    }

    ctx.errors.add(expr->loc, "Invalid assignment target");
    return nullptr;
}

const ast::Type* SemanticAnalyzer::analyze_assign(const ast::AssignExpr& asg,
                                                  const SourceLocation& loc) {
    if (!asg.target) {
        ctx.errors.add(loc, "Assignment target is missing");
        return nullptr;
    }

    const ast::Type* target_type = resolve_lvalue(asg.target, asg.target->loc);
    if (!target_type) return nullptr;

    if (const auto* source = ast::move_source(asg.value)) {
        const auto* dst = std::get_if<ast::VarExpr>(&asg.target->kind);
        const auto* src = std::get_if<ast::VarExpr>(&source->kind);
        if (!dst || !ctx.symbols.lookup(dst->name)) {
            ctx.errors.add(loc, "Move assignment requires a whole variable as destination");
            return nullptr;
        }
        if (src && src->name == dst->name) {
            ctx.errors.add(loc, "Cannot move a variable into itself: " + dst->name);
            return nullptr;
        }
    }
    apply_struct_init_expected(asg.value, target_type);
    const ast::Type* value_type = analyze_expr(asg.value, true);
    if (!value_type) return nullptr;

    AssignCheck chk = check_assignable_value(ctx, target_type, asg.value);
    if (chk == AssignCheck::Reported) return nullptr;
    if (chk != AssignCheck::Ok) {
        if (chk == AssignCheck::LiteralOutOfRange)
            ctx.errors.add(asg.value->loc,
                literal_range_error("assignment", ctx, target_type, value_type));
        else
            ctx.errors.add(asg.value->loc,
                type_mismatch_error("assignment", ctx, target_type, value_type));
        return nullptr;
    }

    if (const auto* root = get_root_var(asg.target)) {
        if (auto* sym = ctx.symbols.lookup(root->name)) {
            mark_symbol_initialized(*sym);
            // Whole-struct assignment initializes all fields of the target.
            if (auto* vs = std::get_if<symb_t::VarSymbol>(&sym->data)) {
                if (vs->type && vs->type->kind == TypeKind::Struct) {
                    // If target is a bare variable assignment (p = ...), all fields set.
                    if (std::holds_alternative<ast::VarExpr>(asg.target->kind)) {
                        mark_all_struct_fields_initialized(ctx, *vs);
                    } else if (const auto* fe = std::get_if<ast::FieldExpr>(&asg.target->kind)) {
                        // p.x = ... (direct field of root variable): mark that field.
                        if (std::holds_alternative<ast::VarExpr>(fe->base->kind)) {
                            vs->initialized_fields.insert(fe->field);
                        }
                    }
                }
            }
        }
    }

    // Implicit 'out' field assignment in struct-returning functions: `x = ...`
    // lowers to writing an out field when resolved as such by resolve_lvalue.
    if (const auto* tgt_var = std::get_if<ast::VarExpr>(&asg.target->kind)) {
        if (current_function_return_type &&
            current_function_return_type->kind == TypeKind::Struct) {
            const bool is_real_symbol = ctx.symbols.lookup(tgt_var->name) != nullptr;
            const bool is_method_field = method_field_type(tgt_var->name) != nullptr;
            if (!is_real_symbol && !is_method_field) {
                if (ctx.types.get_field_type(current_function_return_type->struct_name, tgt_var->name)) {
                    if (auto* out_sym = ctx.symbols.lookup("out")) {
                        if (auto* ovs = std::get_if<symb_t::VarSymbol>(&out_sym->data)) {
                            ovs->initialized_fields.insert(tgt_var->name);
                        }
                    }
                }
            }
        }
    }

    // Track nullability so a later pointer -> reference conversion can be
    // rejected when the pointer can be null.
    mark_may_be_null(ctx, asg.target, asg.value);

    return target_type;
}

const ast::Type* SemanticAnalyzer::analyze_field(const ast::FieldExpr& node,
                                                 const SourceLocation& loc) {
    const ast::Type* base = analyze_expr(node.base);
    if (!base) return nullptr;

    // Compile-time guard check for struct fields with @guard
    if (base->kind == ast::TypeKind::Struct) {
        auto* s_sym = lookup_struct(ctx, base->struct_name);
        if (s_sym) {
            auto* ss = std::get_if<symb_t::StructSymbol>(&s_sym->data);
            if (ss) {
                for (size_t i = 0; i < ss->field_names.size(); ++i) {
                    if (ss->field_names[i] != node.field) continue;
                    for (const auto& fa : ss->field_attributes[i]) {
                        if (fa.name == "guard" && !fa.args.empty()) {
                            auto val = eval_guard_cond(fa.args[0], base->struct_name);
                            if (val && *val == 0) {
                                ctx.errors.add(loc, "guard failed for field '" + node.field + "'");
                                return nullptr;
                            }
                        }
                    }
                    break;
                }
            }
        }
    }

    // Check definite initialization for reads of fields on local struct vars.
    if (const auto* base_var = std::get_if<ast::VarExpr>(&node.base->kind)) {
        if (auto* sym = ctx.symbols.lookup(base_var->name)) {
            if (auto* vs = std::get_if<symb_t::VarSymbol>(&sym->data)) {
                if (vs->type && vs->type->kind == TypeKind::Struct && vs->is_initialized) {
                    // Skip per-field checks for 'this' if it were ever represented
                    // as a struct value (currently pointer) and for containers
                    // initialized by a full value/@init where all fields are marked.
                    if (!struct_field_is_initialized(ctx, *vs, node.field)) {
                        ctx.errors.add(loc, "Use of uninitialized field '" + node.field +
                                            "' of struct variable '" + base_var->name + "'");
                        return nullptr;
                    }
                }
            }
        }
    }

    return resolve_struct_field(ctx, base, node.field, module_namespace, loc);
}

namespace {
    bool is_builtin_type_kind(ast::TypeKind k) {
        return k != ast::TypeKind::Struct
            && k != ast::TypeKind::Generic
            && k != ast::TypeKind::Enum;
    }
}

const ast::Type* SemanticAnalyzer::analyze_binary(const ast::BinaryExpr& b, const ast::Expr* expr) {
    const ast::Type* l = analyze_expr(b.lhs);
    const ast::Type* r = analyze_expr(b.rhs);

    if (!l || !r) return nullptr;

    // Logical AND / OR: bool operands only, result is bool
    if (b.op == ast::BinaryOp::LogicAnd || b.op == ast::BinaryOp::LogicOr) {
        if (l->kind != TypeKind::Bool || r->kind != TypeKind::Bool) {
            ctx.errors.add(expr->loc, "Logical '&&'/'||' operands must be bool");
            return nullptr;
        }
        return ctx.types.get_builtin(TypeKind::Bool);
    }
    const ast::Type* i32_type = ctx.types.get_builtin(TypeKind::I32);

    if (l->kind == TypeKind::Enum && is_numeric_kind(r->kind)) {
        l = i32_type;
    }

    if (r->kind == TypeKind::Enum && is_numeric_kind(l->kind)) {
        r = i32_type;
    }
    // Numeric operands: use the usual arithmetic conversions
    if (is_numeric_kind(l->kind) && is_numeric_kind(r->kind)) {
        if (l->kind != r->kind) {
            if ((is_int_literal(b.lhs) || is_float_literal(b.lhs)) &&
                try_adapt_literal(r, b.lhs)) {
                l = b.lhs->resolved_type;
            } else if ((is_int_literal(b.rhs) || is_float_literal(b.rhs)) &&
                       try_adapt_literal(l, b.rhs)) {
                r = b.rhs->resolved_type;
            }
        }

        const ast::Type* common = common_type(ctx, l, r);
        switch (b.op) {
            case ast::BinaryOp::Eq:
            case ast::BinaryOp::Neq:
            case ast::BinaryOp::Lt:
            case ast::BinaryOp::Lte:
            case ast::BinaryOp::Gt:
            case ast::BinaryOp::Gte:
                return ctx.types.get_builtin(TypeKind::Bool);
            default:
                return common;
        }
    }

    // Pointer vs nullptr: only equality comparisons are supported
    if ((l->kind == TypeKind::NullPtr && r->kind == TypeKind::Pointer) ||
        (r->kind == TypeKind::NullPtr && l->kind == TypeKind::Pointer)) {
        if (b.op == ast::BinaryOp::Eq || b.op == ast::BinaryOp::Neq)
            return ctx.types.get_builtin(TypeKind::Bool);
        ctx.errors.add(expr->loc, "Operator not supported for pointer/nullptr comparison");
        return nullptr;
    }

    // Raw pointers are addresses, so allow bitwise masking/combining them.
    // The result stays a pointer; mixed pointer types require an explicit cast.
    if (l->kind == TypeKind::Pointer && r->kind == TypeKind::Pointer &&
        (b.op == ast::BinaryOp::BitAnd || b.op == ast::BinaryOp::BitOr)) {
        if (!types_equal(l, r)) {
            ctx.errors.add(expr->loc,
                type_mismatch_error("pointer bitwise expression", ctx, l, r));
            return nullptr;
        }
        return l;
    }

    // Non-numeric operands: only equality comparisons are supported
    if (types_equal(l, r)) {
        if (b.op == ast::BinaryOp::Eq || b.op == ast::BinaryOp::Neq)
            return ctx.types.get_builtin(TypeKind::Bool);
        ctx.errors.add(expr->loc, "Operator not supported for this type");
        return nullptr;
    }

    ctx.errors.add(expr->loc, type_mismatch_error("binary expression", ctx, l, r));
    return nullptr;
}

const ast::Type* SemanticAnalyzer::analyze_shift(const ast::ShiftExpr& s, const ast::Expr* expr) {
    const ast::Type* lhs = analyze_expr(s.lhs);
    const ast::Type* rhs = analyze_expr(s.rhs);
    if (!lhs || !rhs) return nullptr;

    // Enums participate in arithmetic as their underlying i32 value.
    const ast::Type* i32_type = ctx.types.get_builtin(TypeKind::I32);
    if (lhs->kind == TypeKind::Enum) lhs = i32_type;
    if (rhs->kind == TypeKind::Enum) rhs = i32_type;

    if (!is_int_kind(lhs->kind)) {
        ctx.errors.add(s.lhs->loc, "Left operand of shift must be an integer, got '" +
                                   lhs->to_string(ctx) + "'");
        return nullptr;
    }
    if (!is_int_kind(rhs->kind)) {
        ctx.errors.add(s.rhs->loc, "Shift amount must be an integer, got '" +
                                   rhs->to_string(ctx) + "'");
        return nullptr;
    }

    // Let an unsuffixed literal adopt the other operand's type, matching the
    // usual arithmetic conversions used for binary expressions.
    if (lhs->kind != rhs->kind) {
        if (is_int_literal(s.rhs) && try_adapt_literal(lhs, s.rhs)) {
            rhs = s.rhs->resolved_type;
        } else if (is_int_literal(s.lhs) && try_adapt_literal(rhs, s.lhs)) {
            lhs = s.lhs->resolved_type;
        }
    }

    if (lhs->kind != rhs->kind) {
        ctx.errors.add(expr->loc, type_mismatch_error("shift expression", ctx, lhs, rhs));
        return nullptr;
    }

    // The left operand determines the result type; the shift amount does not.
    return lhs;
}

const ast::Type* SemanticAnalyzer::analyze_unary(const ast::UnaryExpr& u,
                                                 const SourceLocation& loc){
    const ast::Type* operand = analyze_expr(u.operand);
    if (!operand) return nullptr;

    if (u.op == ast::UnaryOp::Move) {
        const auto* var = std::get_if<ast::VarExpr>(&u.operand->kind);
        auto* sym = var ? ctx.symbols.lookup(var->name) : nullptr;
        if (!sym || !function_scope || sym->scope_depth < function_scope ||
            (sym->scope_depth == function_scope && !std::holds_alternative<symb_t::FuncArgSymbol>(sym->data))) {
            ctx.errors.add(loc, "move requires a whole local or a by-value parameter");
            return nullptr;
        }
        if (operand->kind == TypeKind::Reference || operand->kind == TypeKind::Pointer) {
            ctx.errors.add(loc, "Cannot move a borrowed reference or pointer");
            return nullptr;
        }
        if (!ctx.symbols.has_lifecycle(operand, true)) {
            ctx.errors.add(loc, "move requires a move-only struct");
            return nullptr;
        }
        if (sym->scope_depth < move_scope) {
            ctx.errors.add(loc, "Cannot transfer an outer owner on a conditional or repeated path");
            return nullptr;
        }
        moved.push_back(sym);
        return operand;
    }

    if (u.op == ast::UnaryOp::AddrOf) {
        if (operand->kind == TypeKind::Bool ||
            operand->kind == TypeKind::NullPtr ||
            (operand->kind >= TypeKind::I8 && operand->kind <= TypeKind::F64)) {
            ctx.errors.add(loc, "Cannot take address of a value type '" +
                                operand->to_string(ctx) + "'");
            return nullptr;
        }
        return ctx.types.get_reference(operand);
    }

    if (is_builtin_type_kind(operand->kind)) {
        if (u.op == ast::UnaryOp::Not) {
            if (operand->kind != TypeKind::Bool) {
                ctx.errors.add(loc, "Unary '!' is only supported for bool, got '" +
                                    operand->to_string(ctx) + "'");
                return nullptr;
            }
        } else {
            if (!(operand->kind >= TypeKind::I8 && operand->kind <= TypeKind::F64)) {
                ctx.errors.add(loc, "Unary '-' not supported for type '" +
                                    operand->to_string(ctx) + "'");
                return nullptr;
            }
        }
        return operand;
    }

    ctx.errors.add(loc, "Operator overloading is not supported for type '" +
                        operand->to_string(ctx) + "'");
    return nullptr;
}

void SemanticAnalyzer::check_arg_guard(const ast::Expr* arg, const std::string& call_name) {
    if (!arg) return;

    if (const auto* ve = std::get_if<ast::VarExpr>(&arg->kind)) {
        auto* sym = ctx.symbols.lookup(ve->name);
        if (!sym) return;
        auto* vs = std::get_if<symb_t::VarSymbol>(&sym->data);
        if (!vs || !vs->guard_cond) return;
        auto val = try_eval_const(vs->guard_cond);
        if (val && *val == 0) {
            ctx.errors.add(arg->loc, "guard failed for '" + ve->name +
                                     "' in call to '" + call_name + "'");
            return;
        }
        return;
    }

    if (const auto* fe = std::get_if<ast::FieldExpr>(&arg->kind)) {
        const ast::Type* base_type = fe->base ? fe->base->resolved_type : nullptr;

        if (!base_type || base_type->kind != ast::TypeKind::Struct) return;

        auto* s_sym = lookup_struct(ctx, base_type->struct_name);
        if (!s_sym) return;

        auto* ss = std::get_if<symb_t::StructSymbol>(&s_sym->data);
        if (!ss) return;

        for (size_t i = 0; i < ss->field_names.size(); ++i) {
            if (ss->field_names[i] != fe->field) continue;
            for (const auto& fa : ss->field_attributes[i]) {
                if (fa.name == "guard" && !fa.args.empty()) {
                    auto val = eval_guard_cond(fa.args[0], base_type->struct_name);
                    if (val && *val == 0) {
                        ctx.errors.add(arg->loc, "guard failed for field '" + fe->field +
                                                 "' in call to '" + call_name + "'");
                        return;
                    }
                }
            }
            break;
        }
    }
}

const ast::Type* SemanticAnalyzer::analyze_call(const ast::CallExpr& call,
                                                const SourceLocation& loc) {
    if (!call.callee) {
        ctx.errors.add(loc, "Call callee is missing");
        return nullptr;
    }

    // Method call: <struct expr>.<method>(args). The parser produces a
    // FieldExpr callee for this, which flatten_path cannot handle.
    if (const auto* field_callee = std::get_if<ast::FieldExpr>(&call.callee->kind)) {
        const ast::Type* base_type = analyze_expr(field_callee->base);
        if (!base_type) return nullptr;

        // Auto-deref references and pointers for the receiver.
        if (base_type->kind == TypeKind::Reference && base_type->pointed) {
            base_type = base_type->pointed;
        }
        if (base_type->kind == TypeKind::Pointer && base_type->pointed) {
            base_type = base_type->pointed;
        }

        if (base_type->kind != TypeKind::Struct) {
            ctx.errors.add(loc, "Method call on non-struct type '" +
                                base_type->to_string(ctx) + "': " + field_callee->field);
            return nullptr;
        }

        // Concrete generic structs instantiate their methods lazily; make sure
        // they are materialized before the method symbol lookup.
        ensure_generic_struct_instantiated(base_type);

        return analyze_method_call(call, base_type->struct_name, field_callee->field, loc);
    }

    auto path = support::flatten_path(call.callee);

    if (is_in_region && path.size() == 1 && path[0] == "alloc") {
        if (call.args.size() == 2) {
            // alloc(T, count) - typed allocation
            const auto* type_expr = std::get_if<ast::TypeExpr>(&call.args[0]->kind);
            if (!type_expr) {
                ctx.errors.add(call.args[0]->loc,
                    "First argument to alloc must be a type, e.g. alloc(i32, 10)");
                return nullptr;
            }
            const ast::Type* elem_type = type_expr->type;
            if (current_type_subst) elem_type = ctx.types.substitute_type(elem_type, *current_type_subst);
            elem_type = canonicalize_struct_type(elem_type);
            prepare_lifecycle(elem_type, loc);
            if (!elem_type) {
                ctx.errors.add(call.args[0]->loc, "Invalid element type in alloc");
                return nullptr;
            }
            call.args[0]->resolved_type = elem_type;

            const ast::Type* count_type = analyze_expr(call.args[1]);
            if (!count_type) return nullptr;
            if (!is_int_kind(count_type->kind)) {
                ctx.errors.add(call.args[1]->loc, "alloc count must be an integer");
                return nullptr;
            }

            return ctx.types.get_pointer(elem_type);
        }

        if (call.args.size() != 1) {
            ctx.errors.add(loc, "alloc takes 1 argument (bytes) or 2 arguments (type, count)");
            return nullptr;
        }
        const ast::Type* size_type = analyze_expr(call.args[0]);
        if (!size_type) return nullptr;

        if (!is_int_kind(size_type->kind)) {
            ctx.errors.add(call.args[0]->loc, "alloc argument must be an integer (size in bytes)");
            return nullptr;
        }

        return ctx.types.get_pointer(ctx.types.get_builtin(TypeKind::Void));
    }

    std::string func_name = path.back();
    std::string qualified_func_name = support::join_namespace(path);

    // Check if this is a generic function call
    const auto* generic_def = ctx.types.get_generic_func(qualified_func_name);
    if (generic_def) {
        // Resolve the type arguments for the call. Explicit type args are
        // resolved through the enclosing generic function's own substitution
        // (e.g. calling opt_none<T> inside a body instantiated as
        // slice_at<i32> must resolve T -> i32). When no explicit type args
        // are given, infer them from the actual argument types.
        std::vector<const Type*> resolved_type_args;
        std::vector<const Type*> inferred_arg_types;
        if (!call.type_args.empty()) {
            for (size_t i = 0; i < call.type_args.size(); ++i) {
                const Type* arg_type = call.type_args[i];
                if (current_type_subst) {
                    arg_type = ctx.types.substitute_type(arg_type, *current_type_subst);
                }
                resolved_type_args.push_back(arg_type);
            }
        } else {
            // Infer type params by matching argument types against the
            // generic function's parameter patterns.
            if (call.args.size() != generic_def->args.size()) {
                ctx.errors.add(loc, "Argument count mismatch in generic call to '" + func_name +
                                    "': expected " + std::to_string(generic_def->args.size()) +
                                    ", got " + std::to_string(call.args.size()));
                return nullptr;
            }
            std::unordered_map<std::string, const Type*> inferred;
            bool infer_ok = true;
            for (size_t i = 0; i < call.args.size(); ++i) {
                // Only helps when the parameter type is a concrete struct;
                // generic params still have no inferred type here.
                apply_struct_init_expected(call.args[i], generic_def->args[i].type);
                const Type* arg_type = analyze_expr(call.args[i], true);
                if (!arg_type) return nullptr;
                inferred_arg_types.push_back(arg_type);
                if (!infer_generic_params(generic_def->args[i].type, arg_type, generic_def->params, inferred)) {
                    infer_ok = false;
                    break;
                }
            }
            if (infer_ok) {
                for (const auto& p : generic_def->params) {
                    auto found = inferred.find(p);
                    if (found == inferred.end()) {
                        infer_ok = false;
                        break;
                    }
                    resolved_type_args.push_back(canonicalize_struct_type(found->second));
                }
            }
            if (!infer_ok) {
                ctx.errors.add(loc, "Could not infer type arguments for generic function: " + func_name);
                return nullptr;
            }
        }

        // Build substitution map: param name -> concrete type.
        // Canonicalize each explicit type argument so struct types are
        // qualified the same way declaration types are (e.g. Token becomes
        // <module>::Token, vec<Token> keeps a canonicalized inner arg).
        std::unordered_map<std::string, const Type*> subst;
        if (resolved_type_args.size() != generic_def->params.size()) {
            ctx.errors.add(loc, "Type argument count mismatch for generic function '" +
                                qualified_func_name + "': expected " +
                                std::to_string(generic_def->params.size()) + ", got " +
                                std::to_string(resolved_type_args.size()));
            return nullptr;
        }
        for (size_t i = 0; i < generic_def->params.size(); ++i) {
            subst[generic_def->params[i]] = canonicalize_struct_type(resolved_type_args[i]);
        }

        // Mangle the concrete function name
        std::string mangled = ctx.types.mangle_func_name(qualified_func_name, resolved_type_args);
        const_cast<ast::CallExpr&>(call).resolved_mangled_name = mangled;
        if (current_type_subst && !current_type_subst->empty() &&
            !current_function_name.empty()) {
            ctx.generic_call_mangles[current_function_name][&call] = mangled;
        }

        // Check if already instantiated
        auto* concrete_sym = ctx.symbols.lookup(mangled);
        if (!concrete_sym) {
            // Extract function's namespace for qualifying struct types
            std::vector<std::string> func_ns;
            {
                std::string qn = qualified_func_name;
                auto colon = qn.rfind("::");
                if (colon != std::string::npos) {
                    std::string ns = qn.substr(0, colon);
                    func_ns = support::split_path(ns);
                }
            }

            auto qualify_struct = [&](const Type* type) -> const Type* {
                if (type && type->kind == TypeKind::Struct) {
                    std::vector<const Type*> concrete_type_args;
                    for (const auto* arg : type->type_args) {
                        concrete_type_args.push_back(ctx.types.substitute_type(arg, subst));
                    }
                    std::string base_name = type->struct_name;
                    std::string unmangled;
                    if (ctx.types.is_mangled_name(base_name, unmangled)) {
                        base_name = unmangled;
                    }
                    // Qualify the struct name with the generic function's module
                    // namespace so types defined in the module (e.g. cmp::ordering)
                    // match the caller's qualified references.
                    std::string qualified_base = base_name;
                    if (!func_ns.empty() && base_name.find("::") == std::string::npos) {
                        qualified_base = full_qualified(func_ns, {}, base_name);
                    }
                    return ctx.types.get_deferred_generic(qualified_base, concrete_type_args);
                }
                return ctx.types.substitute_type(type, subst);
            };

            // Create concrete arg types by substitution
            std::vector<const Type*> concrete_arg_types;
            std::vector<ast::FuncArg> concrete_args;
            for (const auto& arg : generic_def->args) {
                concrete_arg_types.push_back(qualify_struct(arg.type));
                concrete_args.push_back(ctx.types.substitute_func_arg(arg, subst));
            }
            const Type* concrete_return = qualify_struct(generic_def->return_type);

            // Create and register the concrete function symbol
            symb_t::FuncOverload concrete_ov;
            concrete_ov.arg_types = concrete_arg_types;
            concrete_ov.return_type = concrete_return;
            concrete_ov.is_extern = generic_def->body == nullptr;
            concrete_ov.is_defined = generic_def->body != nullptr;
            concrete_ov.is_entry = false;
            concrete_ov.attributes = generic_def->attributes;

            ctx.symbols.declare_symbol(mangled, symb_t::Symbol{
                mangled,
                symb_t::FuncSymbol{{std::move(concrete_ov)}},
                {}
            });
            ctx.generic_return_types[mangled] = concrete_return;
            ctx.generic_arg_types[mangled] = concrete_arg_types;

            // Create a concrete FuncStmt for body analysis and IR gen
            ast::FuncStmt concrete_fn_stmt;
            concrete_fn_stmt.name = mangled;
            concrete_fn_stmt.args = concrete_args;
            concrete_fn_stmt.return_type = concrete_return;
            concrete_fn_stmt.type_params = {};
            concrete_fn_stmt.is_extern = generic_def->body == nullptr;
            concrete_fn_stmt.is_forward = false;
            concrete_fn_stmt.is_entry = false;
            concrete_fn_stmt.struct_name = nullptr;
            concrete_fn_stmt.has_body = generic_def->body != nullptr;
            concrete_fn_stmt.body = const_cast<ast::Block*>(generic_def->body);
            concrete_fn_stmt.attributes = generic_def->attributes;

            // The generic body must be analyzed in its defining module's
            // namespace so unqualified references to sibling module
            // declarations (funcs, structs, globals) resolve correctly.
            // Walk from the global namespace (not from the caller's
            // current namespace, which may nest the same names differently).
            // Prefer the generic definition's module namespace (the
            // caller's written path may be unqualified, e.g. a same-file
            // generic), falling back to the call path minus the name.
            std::vector<std::string> func_module_ns = generic_def->module_namespace;
            if (func_module_ns.empty()) {
                func_module_ns.assign(path.begin(), path.end() - 1);
            }

            // Analyze the concrete function body (type-check with concrete types)
            if (concrete_fn_stmt.body) {
                auto* prev_subst = current_type_subst;
                current_type_subst = &subst;
                auto* saved_ns = ctx.symbols.get_current_namespace();
                ctx.symbols.set_current_namespace(ctx.symbols.create_namespace_path(func_module_ns));
                analyze_func(concrete_fn_stmt);
                ctx.symbols.set_current_namespace(saved_ns);
                current_type_subst = prev_subst;
            }

            // Store for IR generation
            ctx.generic_instantiations.push_back(decltype(ctx.generic_instantiations)::value_type{
                std::move(concrete_fn_stmt),
                func_module_ns,
                subst
            });

            concrete_sym = ctx.symbols.lookup(mangled);
        }

        if (!concrete_sym) {
            ctx.errors.add(loc, "Failed to instantiate generic function: " + func_name);
            return nullptr;
        }

        const auto* concrete_fn = symb_t::primary_overload(*concrete_sym);
        if (!concrete_fn) {
            ctx.errors.add(loc, "Invalid concrete function symbol: " + mangled);
            return nullptr;
        }

        // Check argument count and types
        if (concrete_fn->arg_types.size() != call.args.size()) {
            ctx.errors.add(loc, "Argument count mismatch in generic call to '" + func_name +
                                "': expected " + std::to_string(concrete_fn->arg_types.size()) +
                                ", got " + std::to_string(call.args.size()));
            return nullptr;
        }

        for (size_t i = 0; i < call.args.size(); ++i) {
            ast::Expr* arg = call.args[i];
            apply_struct_init_expected(arg, concrete_fn->arg_types[i]);
            // Inference already evaluated each argument, including any move.
            const ast::Type* arg_type = inferred_arg_types.empty()
                ? analyze_expr(arg, true) : inferred_arg_types[i];
            if (!arg_type) return nullptr;

            check_arg_guard(arg, mangled);

            AssignCheck chk = check_assignable_value(ctx, concrete_fn->arg_types[i], arg);
            const std::string context = "argument " + std::to_string(i + 1) +
                                        " in generic call to '" + func_name + "'";
            if (chk == AssignCheck::Reported) return nullptr;
            const SourceLocation arg_loc = arg ? arg->loc : loc;
            if (chk == AssignCheck::LiteralOutOfRange)
                ctx.errors.add(arg_loc, literal_range_error(context, ctx, concrete_fn->arg_types[i], arg_type));
            else if (chk != AssignCheck::Ok)
                ctx.errors.add(arg_loc, type_mismatch_error(context, ctx, concrete_fn->arg_types[i], arg_type));
            if (chk != AssignCheck::Ok) return nullptr;
        }

        return concrete_fn->return_type;
    }

    // Non-generic function lookup
    auto* sym = resolve_qualified(ctx.symbols, path);
    if (!sym) {
        // Inside a method body a bare call with no matching symbol may be a
        // call to a sibling method of the current struct (implicit receiver).
        if (!current_method_struct.empty() && path.size() == 1) {
            auto it = std::find(current_method_sym->method_names.begin(),
                                current_method_sym->method_names.end(), path[0]);
            if (it != current_method_sym->method_names.end()) {
                return analyze_method_call(call, current_method_struct, path[0], loc);
            }
        }
        ctx.errors.add(loc, "Undefined function: " + support::join_namespace(path));
        return nullptr;
    }

    auto* fs = std::get_if<symb_t::FuncSymbol>(&sym->data);
    if (!fs || fs->overloads.empty()) {
        ctx.errors.add(loc, "Callee is not a function: " + support::join_namespace(path));
        return nullptr;
    }

    const std::string call_name = support::join_namespace(path);
    const symb_t::FuncOverload* ov = nullptr;
    std::vector<const Type*> arg_types(call.args.size(), nullptr);
    std::vector<bool> deferred(call.args.size(), false);

    if (fs->overloads.size() == 1) {
        ov = &fs->overloads.front();
        if (ov->arg_types.size() != call.args.size()) {
            ctx.errors.add(loc, "Argument count mismatch in call to '" + call_name +
                                "': expected " + std::to_string(ov->arg_types.size()) +
                                ", got " + std::to_string(call.args.size()));
            return nullptr;
        }
        for (size_t i = 0; i < call.args.size(); ++i) {
            apply_struct_init_expected(call.args[i], ov->arg_types[i]);
            arg_types[i] = call.args[i] ? analyze_expr(call.args[i], true) : nullptr;
            if (!arg_types[i]) return nullptr;
        }
    } else {
        for (size_t i = 0; i < call.args.size(); ++i) {
            deferred[i] = inference_is_deferred(call.args[i]);
            if (deferred[i]) continue;
            arg_types[i] = call.args[i] ? analyze_expr(call.args[i], true) : nullptr;
            if (!arg_types[i]) return nullptr;
        }

        ov = select_overload(*fs, arg_types, deferred, call, ctx, call_name, loc);
        if (!ov) return nullptr;

        for (size_t i = 0; i < call.args.size(); ++i) {
            if (!deferred[i]) continue;
            apply_struct_init_expected(call.args[i], ov->arg_types[i]);
            arg_types[i] = call.args[i] ? analyze_expr(call.args[i], true) : nullptr;
            if (!arg_types[i]) return nullptr;
        }
    }

    if (has_attr(ov->attributes, "ctor") || has_attr(ov->attributes, "dtor")) {
        ctx.errors.add(loc, "Lifecycle methods cannot be called explicitly");
        return nullptr;
    }
    check_visibility(*sym, ov->attributes, call_name, loc);

    if (fs->overloads.size() > 1) {
        const std::string qname = canonical_symbol_qname(*sym, path);
        const std::string ir_name = overload_ir_name(ctx, *ov, qname);
        record_overload_choice(ctx, current_function_name, call, ir_name);
    }

    for (size_t i = 0; i < call.args.size(); ++i) {
        ast::Expr* arg = call.args[i];
        check_arg_guard(arg, call_name);

        AssignCheck chk = check_assignable_value(ctx, ov->arg_types[i], arg);
        const std::string context = "argument " + std::to_string(i + 1) +
                                    " in call to '" + call_name + "'";
        if (chk == AssignCheck::Reported) return nullptr;
        const SourceLocation arg_loc = arg ? arg->loc : loc;
        if (chk == AssignCheck::LiteralOutOfRange)
            ctx.errors.add(arg_loc, literal_range_error(context, ctx, ov->arg_types[i], arg_types[i]));
        else if (chk != AssignCheck::Ok)
            ctx.errors.add(arg_loc, type_mismatch_error(context, ctx, ov->arg_types[i], arg_types[i]));
        if (chk != AssignCheck::Ok) return nullptr;
    }

    return ov->return_type;
}

const ast::Type* SemanticAnalyzer::analyze_index(const ast::IndexExpr& n,
                                                 const SourceLocation& loc) {
    const ast::Type* base_type = analyze_expr(n.base);
    if (!base_type) return nullptr;

    // Auto-deref references
    if (base_type->kind == TypeKind::Reference && base_type->pointed) {
        base_type = base_type->pointed;
    }

    if (base_type->kind != TypeKind::Pointer) {
        ctx.errors.add(loc, "Cannot index non-pointer type '" +
                            base_type->to_string(ctx) + "'");
        return nullptr;
    }

    const ast::Type* elem_type = base_type->pointed;
    if (!elem_type) {
        ctx.errors.add(loc, "Invalid pointer target");
        return nullptr;
    }

    const ast::Type* index_type = analyze_expr(n.index);
    if (!index_type) return nullptr;

    if (index_type->kind == TypeKind::Void) {
        ctx.errors.add(n.index ? n.index->loc : loc,
                       "Index must be an integer, got '" + index_type->to_string(ctx) + "'");
        return nullptr;
    }

    return elem_type;
}

const ast::Type* SemanticAnalyzer::analyze_struct_init(const ast::StructInitExpr& node,
                                                       const SourceLocation& loc) {
    const ast::Type* struct_type = nullptr;

    if (node.type_ref) {
        if (auto* var = std::get_if<ast::VarExpr>(&node.type_ref->kind)) {
            if (!node.type_args.empty()) {
                // The body is shared, so resolve `T` for this instantiation.
                std::vector<const Type*> resolved_args;
                for (const auto* arg : node.type_args) {
                    const Type* resolved = arg;
                    if (current_type_subst && !current_type_subst->empty()) {
                        resolved = ctx.types.substitute_type(resolved, *current_type_subst);
                    }
                    resolved_args.push_back(canonicalize_struct_type(resolved));
                }
                struct_type = ctx.types.get_generic_instantiation(var->name, resolved_args);
            }
            if (!struct_type) {
                struct_type = ctx.types.get_struct(var->name);
            }
        } else if (auto* ns = std::get_if<ast::NamespaceExpr>(&node.type_ref->kind)) {
            auto expr = ast::Expr{*ns, node.type_ref->loc};
            auto path = support::flatten_path(&expr);
            std::string full_name = support::join_namespace(path);
            struct_type = node.type_args.empty() ? ctx.types.get_struct(full_name)
                : ctx.types.get_deferred_generic(full_name, node.type_args);
        } else if (auto* te = std::get_if<ast::TypeExpr>(&node.type_ref->kind)) {
            struct_type = te->type;
        } else {
            ctx.errors.add(node.type_ref->loc, "Invalid type in struct initialization");
            return nullptr;
        }
    } else {
        ctx.errors.add(loc, "Cannot infer struct type from context; use Type{...} syntax");
        return nullptr;
    }

    if (!struct_type) {
        ctx.errors.add(node.type_ref->loc, "Unknown struct type");
        return nullptr;
    }

    if (struct_type->kind != TypeKind::Struct) {
        ctx.errors.add(node.type_ref->loc, "Type is not a struct");
        return nullptr;
    }

    struct_type = canonicalize_struct_type(struct_type);
    prepare_lifecycle(struct_type, loc);

    // Look up struct symbol
    auto* sym = lookup_struct(ctx, struct_type->struct_name);
    if (!sym) {
        ctx.errors.add(node.type_ref->loc, "Unknown struct: " + struct_type->struct_name);
        return nullptr;
    }

    auto* ss = std::get_if<symb_t::StructSymbol>(&sym->data);
    if (!ss) {
        ctx.errors.add(node.type_ref->loc, "Invalid struct symbol: " + struct_type->struct_name);
        return nullptr;
    }

    // `T{}` zero-initializes all fields and ignores struct field defaults.
    // It is also exempt from the exact positional argument count rule.
    if (!node.args.empty()) {
        if (node.args.size() != ss->field_names.size()) {
            ctx.errors.add(node.type_ref->loc,
                "Struct init argument count mismatch for " + struct_type->struct_name +
                ": expected " + std::to_string(ss->field_names.size()) +
                ", got " + std::to_string(node.args.size()));
            return nullptr;
        }

        // Validate argument types. A nested `{...}` gets the field type from
        // this struct declaration, just like a variable initializer does.
        for (size_t i = 0; i < node.args.size(); ++i) {
            apply_struct_init_expected(node.args[i], ss->field_types[i]);
            const ast::Type* arg_type = analyze_expr(node.args[i], true);
            if (!arg_type)
                return nullptr;

            AssignCheck chk = check_assignable_value(ctx, ss->field_types[i], node.args[i]);
            const std::string context = "struct init field '" + ss->field_names[i] + "'";
            if (chk == AssignCheck::Reported) return nullptr;
            if (chk == AssignCheck::LiteralOutOfRange)
                ctx.errors.add(node.args[i]->loc,literal_range_error(context, ctx, ss->field_types[i], arg_type));
            else if (chk != AssignCheck::Ok)
                ctx.errors.add(node.args[i]->loc, type_mismatch_error(context, ctx, ss->field_types[i], arg_type));
            if (chk != AssignCheck::Ok)
                return nullptr;
        }
    }

    return canonicalize_struct_type(struct_type);
}

const ast::Type* SemanticAnalyzer::analyze_block(const ast::Block* block) {
    if (!block) return ctx.types.get_builtin(TypeKind::Void);

    ScopeGuard scope(ctx.symbols);

    for (const auto& stmt : block->stmts) {
        if (stmt) {
            analyze_stmt(stmt);
        }
    }

    std::erase_if(moved, [&](const auto* sym) { return sym->scope_depth == ctx.symbols.scope_depth(); });
    return ctx.types.get_builtin(TypeKind::Void);
}

const ast::Type* SemanticAnalyzer::analyze_namespace(const ast::NamespaceExpr& n,
                                                     const SourceLocation& loc) {
    auto expr = ast::Expr{n, loc};
    auto path = support::flatten_path(&expr);
    auto* sym = resolve_qualified(ctx.symbols, path);

    if (!sym) {
        const std::string qualified = support::join_namespace(path);
        ctx.errors.add(loc, "Undefined qualified symbol: '" + qualified + "'");
        return nullptr;
    }

    check_visibility(*sym, support::join_namespace(path), loc);

    if (auto* vt = std::get_if<symb_t::VarSymbol>(&sym->data)) {
        return vt->type;
    }
    if (const auto* ft = std::get_if<symb_t::FuncSymbol>(&sym->data)) {
        if (ft->overloads.empty()) return nullptr;
        if (ft->overloads.size() > 1) {
            ctx.errors.add(loc, "Cannot use overloaded function '" +
                                support::join_namespace(path) + "' as a value");
            return nullptr;
        }
        return ft->overloads.front().return_type;
    }
    if (std::get_if<symb_t::StructSymbol>(&sym->data)) {
        return nullptr;
    }

    ctx.errors.add(loc, "Qualified path '" + support::join_namespace(path) + "' is not a value");
    return nullptr;
}
bool is_numeric(ast::TypeKind kind) {
    switch (kind) {
        case ast::TypeKind::I8: case ast::TypeKind::I16:
        case ast::TypeKind::I32: case ast::TypeKind::I64:
        case ast::TypeKind::U8: case ast::TypeKind::U16:
        case ast::TypeKind::U32: case ast::TypeKind::U64:
        case ast::TypeKind::F32: case ast::TypeKind::F64:
            return true;
        default:
            return false;
    }
}

int type_size(const ast::Type* t) {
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
        default: return 0;
    }
}

const ast::Type* SemanticAnalyzer::analyze_cast(const ast::CastExpr& n,
                                                const SourceLocation& loc) {
    const ast::Type* value_type = analyze_expr(n.value);
    if(!value_type) return nullptr;

    const ast::Type* target = n.target;
    if (!target) {
        ctx.errors.add(loc, "Cast target type is missing");
        return nullptr;
    }
    // Substitute generic type params when inside a concrete instantiation
    if (current_type_subst && !current_type_subst->empty()) {
        target = ctx.types.substitute_type(target, *current_type_subst);
    }
    target = canonicalize_struct_type(target);
    switch (n.kind) {
        case ast::CastKind::ValueCast:
        case ast::CastKind::Format:
            // str is *char, so "number as str" is a cast to a pointer: it is
            // the only pointer-producing value cast and lowers to qk_format_*.
            if (is_str_type(target)) {
                if (!is_numeric(value_type->kind)) {
                    ctx.errors.add(loc, "'as str' requires a numeric value, got '" +
                                        value_type->to_string(ctx) + "'");
                    return nullptr;
                }
            } else if (!is_numeric(value_type->kind) || !is_numeric(target->kind)) {
                ctx.errors.add(loc, "Only numeric conversions are allowed with 'as': '" +
                                    value_type->to_string(ctx) + "' to '" +
                                    target->to_string(ctx) + "'");
                return nullptr;
            }
            break;
        case ast::CastKind::Bitcast:
            if ((target->kind == TypeKind::Pointer || target->kind == TypeKind::Reference) &&
                target->pointed && target->pointed->kind == TypeKind::Struct) {
                prepare_lifecycle(target->pointed, loc);
                if (ctx.symbols.has_lifecycle(target->pointed, true) &&
                    !((value_type->kind == TypeKind::Pointer || value_type->kind == TypeKind::Reference) &&
                      types_equal(value_type->pointed, target->pointed)) &&
                    try_eval_const(n.value) != 0) {
                    ctx.errors.add(loc, "Cannot treat raw storage as live owning objects");
                    return nullptr;
                }
            }
            if (ctx.symbols.has_lifecycle(value_type, true) || ctx.symbols.has_lifecycle(target, true)) {
                ctx.errors.add(loc, "Cannot bitcast an owning struct value");
                return nullptr;
            }
            if (value_type->kind == TypeKind::Pointer || target->kind == TypeKind::Pointer ||
                value_type->kind == TypeKind::Reference || target->kind == TypeKind::Reference) {
            } else if (type_size(value_type) != type_size(target)) {
                ctx.errors.add(loc, "'as!' requires types of the same size: '" +
                                    value_type->to_string(ctx) + "' (" +
                                    std::to_string(type_size(value_type)) + " bytes) to '" +
                                    target->to_string(ctx) + "' (" +
                                    std::to_string(type_size(target)) + " bytes)");
                return nullptr;
            }
            break;
    }
    return target;
}

// TypeContext::type_size() is const and cannot instantiate anything, so a
// struct field whose type is an uninstantiated generic (slice<u8>, vec<Token>)
// counts as zero bytes and silently yields a too-small sizeof. Materialize every
// generic reachable from `t` first, so field sizes resolve consistently no
// matter which module happens to be compiled first. Pointer targets are not
// walked: they never contribute to a size and their field graphs are cyclic.
void materialize_generics(const ast::Type* t, types::TypeContext& types,
                          std::set<std::string>& seen) {
    if (!t) return;
    if (t->kind == TypeKind::Struct) {
        if (!seen.insert(t->struct_name).second) return;
        if (!t->type_args.empty()) {
            types.try_instantiate(t->struct_name, t->type_args);
        }
        for (const ast::Type* arg : t->type_args) {
            materialize_generics(arg, types, seen);
        }
        if (const auto* fields = types.get_struct_fields(t->struct_name)) {
            for (const auto& field : *fields) {
                materialize_generics(field.second, types, seen);
            }
        }
    }
}

void materialize_generics(const ast::Type* t, types::TypeContext& types) {
    std::set<std::string> seen;
    materialize_generics(t, types, seen);
}

const ast::Type* SemanticAnalyzer::analyze_sizeof(const ast::SizeofExpr& n,
                                                  const SourceLocation& loc) {
    const ast::Type* type = n.type;
    if (!type) {
        ctx.errors.add(loc, "sizeof requires a type");
        return nullptr;
    }
    if (current_type_subst && !current_type_subst->empty()) {
        type = ctx.types.substitute_type(type, *current_type_subst);
    }
    // Materialize generic struct instantiations reachable from this type so
    // their sizes can be computed (e.g. sizeof(vec<Token>) inside a generic
    // function body, or a struct whose field is slice<u8>).
    materialize_generics(type, ctx.types);
    int sz = ctx.types.type_size(type);
    if (sz <= 0) {
        ctx.errors.add(loc, "sizeof: unsupported type or zero size: '" +
                            type->to_string(ctx) + "'");
        return nullptr;
    }
    // Do not write the concrete type back into the shared body; IR gen
    // substitutes at read time.
    return ctx.types.get_builtin(TypeKind::U64);
}

} // namespace quant::sm
