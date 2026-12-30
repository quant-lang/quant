#pragma once

#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>
#include <string>
#include <optional>

#include "quant/frontend/ast.h"
#include "quant/support/alloc.h"
#include "utils/errors.h"

namespace quant::symb_t {

    struct VarSymbol {
        const ast::Type* type;
        bool is_mut;
        bool is_initialized;
        std::optional<int64_t> const_value;
        ast::Expr* guard_cond = nullptr;
        // True if this pointer may be null at runtime.
        bool may_be_null = false;
        // For struct-typed variables: field names known to be initialized.
        std::unordered_set<std::string> initialized_fields;
    };

    struct FuncArgSymbol {
        const ast::Type* type;
        bool is_mut;
    };
    struct FuncOverload {
        std::vector<const ast::Type*> arg_types;
        const ast::Type* return_type;

        bool is_extern = false;
        bool is_defined = false;
        bool is_entry = false;

        const ast::FuncStmt* func_decl = nullptr;

        // attributes of a specific overload (@export, @syscall, @private)
        std::vector<ast::Attribute> attributes;

        // Canonical name for the IR, resolve once
        std::string ir_name;
    };
    struct FuncSymbol {
        std::vector<FuncOverload> overloads;
    };
    struct StructSymbol {
        std::vector<std::string> field_names;
        std::vector<const ast::Type*> field_types;
        std::vector<std::vector<ast::Attribute>> field_attributes;
        // True when the field has an explicit/default initializer or an
        // initialization marker (e.g. @init lowered/kept by attribute lowering).
        std::vector<bool> field_has_default;
        std::vector<const ast::Expr*> field_defaults;
        std::vector<std::string> method_names;

        std::string qualified_name;
        std::string ctor_method; // "" if none
        std::string dtor_method; // "" if none
    };
    struct Symbol;

    struct EnumSymbol {
        std::vector<std::string> variant_names;
        // Variant name -> symbol for this enum only
        std::unordered_map<std::string, Symbol*> variant_symbols;
        const ast::Type* type = nullptr;
    };
    using SymbolData = std::variant<
        VarSymbol,
        FuncArgSymbol,
        FuncSymbol,
        StructSymbol,
        EnumSymbol
    >;

    struct Symbol {
        std::string name;
        SymbolData data;
        std::vector<ast::Attribute> attributes;
        std::vector<std::string> owning_module;
        size_t scope_depth = 0;
        std::string qualified_name;
    };

    // Signature lookup helpers. All of them use structural type equality so
    // the same signature written in two modules is recognised as one overload.
    const FuncOverload* find_overload(const FuncSymbol& fs,
                                      const std::vector<const ast::Type*>& arg_types);
    FuncOverload* find_overload(FuncSymbol& fs,
                                const std::vector<const ast::Type*>& arg_types);
    const FuncOverload* find_overload_by_ir_name(const FuncSymbol& fs, const std::string& ir_name);
    const FuncOverload* primary_overload(const Symbol& sym);
    FuncOverload* primary_overload(Symbol& sym);

    struct Namespace {
        std::string name;
        Namespace* parent = nullptr;

        std::unordered_map<std::string, Symbol*> symbols;
        std::unordered_map<std::string, Namespace*> children;
        std::vector<Namespace*> imports;
        bool module = false;
    };
    class SymbolTable {
    public:
        SymbolTable(memory::Arena& a);

        size_t scope_depth() const { return scopes.size(); }
        void enter_scope();
        void exit_scope();

        bool enter_namespace(const std::string& name);
        void exit_namespace();

        Namespace* resolve_namespace(const std::vector<std::string>& path);

        bool declare(const ast::VarDecl& decl);
        bool declare(const ast::FuncArg& arg);
        bool declare(const ast::FuncStmt& fn);
        bool declare(const ast::StructDecl& str);
        bool declare_method(const std::string& struct_name, const ast::FuncStmt& fn);
        // Declare an enum. Variants are registered globally for bare-name
        // access (first declaration wins) and, additionally, per-enum so
        // qualified access resolves to the correct enum's variant.
        bool declare_enum(const std::string& enum_name,
            const std::vector<std::string>& variants,
            const std::vector<ast::Attribute>& attrs,
            const ast::Type* variant_type);
        bool declare_struct(const std::string& name,
            const std::vector<std::pair<std::string, const ast::Type*>>& fields,
            const std::vector<ast::Attribute>& attrs = {},
            const std::vector<std::vector<ast::Attribute>>& field_attrs = {},
            const std::vector<bool>& field_has_default = {});
        bool declare_struct_global(const std::string& name,
            const std::vector<std::pair<std::string, const ast::Type*>>& fields,
            const std::vector<ast::Attribute>& attrs = {},
            const std::vector<std::vector<ast::Attribute>>& field_attrs = {},
            const std::vector<bool>& field_has_default = {});
        bool declare_struct_in_ns(const std::vector<std::string>& ns_path,
            const std::string& name,
            const std::vector<std::pair<std::string, const ast::Type*>>& fields,
            const std::vector<ast::Attribute>& attrs = {},
            const std::vector<std::vector<ast::Attribute>>& field_attrs = {},
            const std::vector<bool>& field_has_default = {});
        bool declare(const ast::RegionStmt& reg);

        bool declare_symbol(const std::string& name, Symbol symbol, bool preserve_owning_module = false);
        // Declare a symbol directly in the given namespace (created if needed),
        // bypassing any active lexical scopes. Used for lazily instantiated
        // generic struct methods so they stay resolvable from any call site.
        bool declare_symbol_in_namespace(const std::vector<std::string>& ns_path,
                                         const std::string& name, Symbol symbol);

        void import_namespace(Namespace* ns);
        Symbol* lookup(const std::string& name);
        StructSymbol* struct_info(const ast::Type* type);
        bool has_lifecycle(const ast::Type* type, bool destruction_only = false);
        Symbol* lookup_qualified(const std::vector<std::string>& path);
        Symbol* lookup_current_namespace(const std::string& name);
        Namespace* get_current_namespace() const { return current_namespace; }
        void set_current_namespace(Namespace* ns) { current_namespace = ns; }

        void mark_initialized(const std::string& name);
        Namespace* create_namespace_path(const std::vector<std::string>& path);

        void set_current_module_ns(const std::vector<std::string>& ns);
        const std::vector<std::string>& get_current_module_ns() const;

        // Error sink used to report declaration-level errors (e.g. duplicate
        // methods); the compiler's ErrorBag counts them and aborts compilation.
        void set_error_bag(ErrorBag* bag) { error_bag = bag; }

    private:
        memory::Arena& arena;
        ErrorBag* error_bag = nullptr;
        Namespace* global_namespace;
        Namespace* current_namespace = nullptr;

        // Only the innermost lexical scope / current namespace: overloads of
        // the same name must not merge across namespaces.
        Symbol* lookup_in_current_container(const std::string& name);
        bool declare_function_impl(const std::string& name, const ast::FuncStmt& fn);

        struct Scope {
            std::unordered_map<std::string, Symbol> symbols;
            std::vector<Namespace*> imports;
        };
        std::vector<Scope> scopes;
        std::vector<std::string> current_module_ns;
    };

}
