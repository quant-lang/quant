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

    struct DtorEntry { Local local; const ast::Type* type; };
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
        size_t dtor_mark = 0;
    };
    std::vector<RegionInfo> region_stack;

    explicit IRGenerator(CompilerContext& c);

    // Entry

    void gen_program(std::span<quant::modules::Module* const> modules);
    void gen_module(const quant::modules::Module& mod);
    // Functions

    void gen_function(const ast::FuncStmt& fn);

    // For runtime attributes. (Now there is only 1 runtime attribute - init)
    // void emit_attr_lowering(const std::string& var_name);
    // void emit_attr_lowering(const std::string& var_name, const std::vector<ast::Attribute>& attrs);

    // Statements

    void gen_stmt(const ast::Stmt& stmt);
    void gen_block(const ast::Block& block);
    void gen_region(const ast::RegionStmt& reg);
    void emit_dtors_to(size_t mark);
    void emit_struct_dtor(Local local, const ast::Type* type);
    void emit_struct_ctor(Local local, const ast::Type* type);
    void register_struct_dtor(Local local, const ast::Type* type);

    // Expressions

    Reg gen_expr(const ast::Expr& expr);

    // Generate an expression and emit an implicit widening cast to `target`
    // when the value's type differs numerically from the destination type.
    Reg gen_expr_as(const ast::Expr& expr, const ast::Type* target);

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
