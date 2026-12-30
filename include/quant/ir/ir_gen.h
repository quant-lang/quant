#pragma once

#include "qu-ir/ir.h"
#include "quant/frontend/ast.h"
#include "quant/support/compiler_context.h"
#include "quant/modules/module.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>
#include <string>
#include <span>

namespace quant::codegen {

struct IRGenerator {
    CompilerContext& ctx;

    IRProgram program;

    IRFunction* current_func = nullptr;
    const ast::Type* current_func_return_type = nullptr;
    const modules::Module* current_module = nullptr;

    // Struct name of the method currently being generated (empty for free
    // functions). Used to resolve bare field names to the receiver.
    std::string current_method_struct_name;

    Reg next_reg = 0;
    Local next_local = 0;
    Label next_label = 0;

    bool current_terminated = false;

    // break/continue jump targets.
    // break_labels is pushed by while and switch;
    // continue_labels is pushed only by while.
    std::vector<Label> break_labels;
    std::vector<Label> continue_labels;
    std::vector<size_t> break_dtor_marks;
    std::vector<size_t> continue_dtor_marks;

    enum class Cleanup { Object, Region, Hook, Arrays };
    enum class Borrow { None, Expression, Stored };
    struct DtorEntry {
        Local local;
        const ast::Type* type;
        Cleanup kind = Cleanup::Object;
        bool moved = false;
        Local snapshot = 0;
        Borrow borrow = Borrow::None;
    };
    struct Startup {
        const modules::Module* module;
        const ast::VarDecl* var;
        const ast::DynamicStmt* hooks;
        symb_t::Namespace* scope = nullptr;
    };
    const ast::FuncStmt* entry = nullptr;
    std::vector<Startup> startup;
    std::vector<bool> has_break;
    std::vector<DtorEntry> dtor_stack;
    std::vector<size_t> dtor_scope_marks;

    // function name -> id
    std::unordered_map<std::string, uint32_t> function_ids;

    // global variable name -> id
    std::unordered_map<std::string, uint32_t> global_ids;

    // variable scopes
    std::vector<std::unordered_map<std::string, Local>> local_scopes;

    // variable type scopes
    std::vector<std::unordered_map<std::string, const ast::Type*>> type_scopes;

    // local variable attributes (for runtime attrs)
    std::unordered_map<std::string, std::vector<ast::Attribute>> local_var_attrs;

    // namespace nesting
    std::vector<std::string> namespace_stack;

    // module namespace of the generic instantiation being generated (if any)
    std::vector<std::string> generic_module_ns;

    // substitution map of the generic instantiation being generated (if any),
    // used to resolve nested generic calls whose type args are still the
    // generic params (e.g. opt_none<T> inside slice_at<i32>).
    const std::unordered_map<std::string, const ast::Type*>* current_type_subst = nullptr;

    // Expected type for an implicit `{...}` initializer, from the enclosing
    // declaration or call.
    const ast::Type* struct_init_expected = nullptr;

    struct RegionInfo {
        Local region_local;  // local slot holding pointer to Region struct
        Local head;
        Local limit;
        Local resume;
        Label cleanup;
        size_t depth;
        std::vector<const ast::Type*> arrays;
        std::vector<Label> exits;
    };
    std::vector<RegionInfo> region_stack;

    explicit IRGenerator(CompilerContext& c);

    // Entry

    void gen_program(std::span<quant::modules::Module* const> modules);
    void gen_module(const quant::modules::Module& mod);
    // Functions

    void gen_function(const ast::FuncStmt& fn);
    void gen_body(const ast::FuncStmt& fn);
    void gen_startup();

    // For runtime attributes. (Now there is only 1 runtime attribute - init)
    // void emit_attr_lowering(const std::string& var_name);
    // void emit_attr_lowering(const std::string& var_name, const std::vector<ast::Attribute>& attrs);

    // Statements

    void gen_stmt(const ast::Stmt& stmt);
    void gen_block(const ast::Block& block);
    void gen_region(const ast::RegionStmt& reg);
    void emit_dtors_to(size_t mark);
    void finish_temporaries(size_t mark);
    Reg field_address(Reg base, uint32_t offset);
    void copy_struct(Reg dst, Reg src, const ast::Type* type);
    void emit_struct_hook(Reg ptr, const ast::Type* type, bool destroy);
    void emit_struct_dtor(Reg ptr, const ast::Type* type);
    void emit_struct_ctor(Reg ptr, const ast::Type* type, bool defaults);
    void register_struct_dtor(Local local, const ast::Type* type);
    DtorEntry* owner(const ast::Expr& expr);
    void check_live(Local local, const std::string& name);
    Reg gen_condition(const ast::Expr& expr);
    Reg gen_raw_expr(const ast::Expr& expr);
    void check_region(Reg valid, Local region);
    Reg gen_typed_alloc(const ast::Type* type, Reg count);
    void emit_array_loop(Reg ptr, Reg count, const ast::Type* type, bool destroy);
    void drain_arrays(RegionInfo& region, Reg limit);
    void emit_region_cleanup(const RegionInfo& region);

    // Expressions

    Reg gen_expr(const ast::Expr& expr);

    // Generate an expression and emit an implicit widening cast to `target`
    // when the value's type differs numerically from the destination type.
    Reg gen_expr_as(const ast::Expr& expr, const ast::Type* target, bool argument = false);

private:

    // Helpers

    // Resolve expression types from the current scopes instead of the
    // stale `resolved_type` in the shared AST.
    const ast::Type* expr_static_type(const ast::Expr& expr);

    // Concrete type of a struct literal whose args may still be generic.
    const ast::Type* struct_init_type(const ast::StructInitExpr& node);

    // Semantics mangled name for an implicit generic call in this function.
    std::string implicit_call_mangled(const ast::CallExpr& call);

    Reg new_reg();
    Local new_local();
    Label new_label();

    void emit(const IRInst& inst);

    IRBinaryOp map_op(ast::BinaryOp op);

    // Overload support: single-signature functions keep their legacy qname so
    // the precompiled stdlib ABI stays intact; real overloads get a dedicated
    // mangled name recorded on the overload itself.
    std::string function_ir_key(const std::string& qname, const ast::FuncStmt& fn);
    const symb_t::FuncOverload* resolve_call_overload(const ast::CallExpr& node,
                                                      symb_t::Symbol& sym);
    uint32_t resolve_function_name(const std::string& name);
};

} // namespace quant::codegen
