#pragma once

#include <optional>
#include <unordered_map>
#include <vector>

#include "quant/frontend/ast.h"
#include "quant/support/compiler_context.h"
#include "quant/attributes/attributes.h"
#include "quant/modules/module.h"

namespace quant::sm {

class SemanticAnalyzer {
    public:
        explicit SemanticAnalyzer(CompilerContext& ctx,
                  std::vector<std::string> ns)
    : ctx(ctx), module_namespace(std::move(ns)) {}

        static void analyze_modules(CompilerContext& ctx, const std::vector<modules::Module*>& ordered);

    private:
        enum class Pass { Names, Declarations, Globals, Bodies };
        void analyze(modules::Module& mod, Pass pass);

        CompilerContext& ctx;
        const ast::Type* current_function_return_type = nullptr;
        size_t function_scope = 0;
        size_t move_scope = 0;
        std::vector<const symb_t::Symbol*> moved;
        bool check_live(const symb_t::Symbol& symbol, const SourceLocation& loc);
        // Current function key in the same <struct>::<name> form IR gen uses.
        std::string current_function_name;
        std::vector<std::string> module_namespace;
        std::vector<std::string> namespace_path;
        bool is_in_region = false;
        int loop_depth = 0;           // nesting depth of while loops
        int break_depth = 0;          // nesting depth of loops and switches ('break' targets)
        int dynamic_depth = 0;        // nesting depth of dynamic constructs (buffers allowed)
        int namespace_depth = 0;      // nesting depth of namespace blocks (module-level only)
        const std::unordered_map<std::string, const ast::Type*>* current_type_subst = nullptr;

        // Struct that the currently analyzed function is a method of (empty
        // for free functions). Its fields are implicitly in scope inside the
        // method body, so bare field names read/write through the receiver.
        std::string current_method_struct;
        const symb_t::StructSymbol* current_method_sym = nullptr;

        void analyze_stmt(ast::Stmt* stmt);
        const ast::Type* analyze_expr(ast::Expr* expr, bool allow_move = false);
        const ast::Type* analyze_block(const ast::Block* block);
        const ast::Type* resolve_lvalue(ast::Expr* expr, const SourceLocation& loc);
        void collect_names(const std::vector<ast::Stmt*>& stmts);
        void collect_declarations(const std::vector<ast::Stmt*>& stmts);
        void analyze_globals(const std::vector<ast::Stmt*>& stmts);

        // Canonicalize unqualified struct type names to their module-qualified
        // form so cross-module references (qualified or via `using`) match the
        // types used inside the defining module (e.g. cmp::ordering).
        const ast::Type* canonicalize_struct_type(const ast::Type* type);

        void apply_struct_init_expected(ast::Expr* expr, const ast::Type* expected);

        void analyze_var_decl(ast::VarDecl& var, const SourceLocation& loc);
        void analyze_struct_decl(ast::StructDecl& str, const SourceLocation& loc);
        void analyze_enum_decl(const ast::EnumDecl& enm, const SourceLocation& loc);
        void analyze_namespace_stmt(const ast::NamespaceStmt& stmt);
        void analyze_expr_stmt(const ast::ExprStmt& expr);
        void analyze_return(const ast::ReturnStmt& ret, const SourceLocation& loc);
        void analyze_break(const ast::BreakStmt& br, const SourceLocation& loc);
        void analyze_continue(const ast::ContinueStmt& cont, const SourceLocation& loc);
        void analyze_func(const ast::FuncStmt& func, const SourceLocation& loc = {});
        void analyze_if(const ast::IfStmt& stmt);
        void analyze_else_if(const ast::ElseIfStmt& stmt);
        void analyze_while(const ast::WhileStmt& stmt);
        void check_condition(const ast::Expr* condition, const std::string& what);
        void analyze_switch(ast::SwitchStmt& stmt, const SourceLocation& loc);
        void analyze_region(const ast::RegionStmt& reg);
        void analyze_using(const ast::UsingStmt& us, const SourceLocation& loc);
        void analyze_dynamic_stmt(ast::DynamicStmt& d, const SourceLocation& loc);
        void analyze_attribute(const ast::Attribute& attribute, const attrs::AttributeTarget target, const SourceLocation& loc);
        void check_visibility(const symb_t::Symbol& sym, const std::string& context, const SourceLocation& loc);
        void check_visibility(const symb_t::Symbol& sym,
                              const std::vector<ast::Attribute>& attrs,
                              const std::string& context,
                              const SourceLocation& loc);
        void check_arg_guard(const ast::Expr* arg, const std::string& call_name);
        const ast::Type* analyze_method_call(const ast::CallExpr& call,
                                             const std::string& struct_name,
                                             const std::string& method_name,
                                             const SourceLocation& loc);
        const ast::Type* method_field_type(const std::string& name) const;

        void prepare_lifecycle(const ast::Type* type, const SourceLocation& loc);
        void ensure_generic_struct_instantiated(const ast::Type* type, const std::string& method = {});
        void instantiate_generic_methods(const std::string& struct_name,
                                         const std::vector<const Type*>& type_args,
                                         const std::string& requested,
                                         const types::GenericStructDef* def);

        const ast::Type* analyze_var(const ast::VarExpr&, const ast::Expr*);
        const ast::Type* analyze_assign(const ast::AssignExpr&, const SourceLocation& loc);
        const ast::Type* analyze_binary(const ast::BinaryExpr&, const ast::Expr* expr);
        const ast::Type* analyze_unary(const ast::UnaryExpr&, const SourceLocation& loc);
        const ast::Type* analyze_call(const ast::CallExpr&, const SourceLocation& loc);
        const ast::Type* analyze_field(const ast::FieldExpr&, const SourceLocation& loc);
        const ast::Type* analyze_namespace(const ast::NamespaceExpr&, const SourceLocation& loc);
        const ast::Type* analyze_cast(const ast::CastExpr&, const SourceLocation& loc);
        const ast::Type* analyze_index(const ast::IndexExpr&, const SourceLocation& loc);
        const ast::Type* analyze_struct_init(const ast::StructInitExpr&, const SourceLocation& loc);
        const ast::Type* analyze_sizeof(const ast::SizeofExpr&, const SourceLocation& loc);
        const ast::Type* analyze_shift(const ast::ShiftExpr&, const ast::Expr* expr);

        std::optional<int64_t> try_eval_const(const ast::Expr* expr);
        std::optional<int64_t> eval_guard_cond(const ast::Expr* expr, const std::string& struct_name);
    };

} // namespace quant::sm
