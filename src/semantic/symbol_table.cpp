#include "quant/support/symbol_path.h"
#include "quant/semantic/symbol_table.h"
#include "utils/logger.h"
#include "quant/support/compiler_context.h"
#include "quant/support/type_context.h"


#include <algorithm>
#include <type_traits>
#include <utility>

using namespace utils::logger;

namespace quant::symb_t {

    namespace {
        bool same_signature(const std::vector<const ast::Type*>& a,
                            const std::vector<const ast::Type*>& b) {
            if (a.size() != b.size()) return false;
            for (size_t i = 0; i < a.size(); ++i) {
                if (!types::types_equal(a[i], b[i])) return false;
            }
            return true;
        }
    }

    const FuncOverload* find_overload(const FuncSymbol& fs,
                                      const std::vector<const ast::Type*>& arg_types) {
        for (const auto& ov : fs.overloads) {
            if (same_signature(ov.arg_types, arg_types)) return &ov;
        }
        return nullptr;
    }

    FuncOverload* find_overload(FuncSymbol& fs,
                                const std::vector<const ast::Type*>& arg_types) {
        for (auto& ov : fs.overloads) {
            if (same_signature(ov.arg_types, arg_types)) return &ov;
        }
        return nullptr;
    }

    const FuncOverload* find_overload_by_ir_name(const FuncSymbol& fs, const std::string& ir_name) {
        if (ir_name.empty()) return nullptr;
        for (const auto& ov : fs.overloads) {
            if (ov.ir_name == ir_name) return &ov;
        }
        return nullptr;
    }

    const FuncOverload* primary_overload(const Symbol& sym) {
        const auto* fs = std::get_if<FuncSymbol>(&sym.data);
        if (!fs || fs->overloads.empty()) return nullptr;
        return &fs->overloads.front();
    }

    FuncOverload* primary_overload(Symbol& sym) {
        auto* fs = std::get_if<FuncSymbol>(&sym.data);
        if (!fs || fs->overloads.empty()) return nullptr;
        return &fs->overloads.front();
    }

    SymbolTable::SymbolTable(memory::Arena& a) : arena(a){
        global_namespace = memory::make<Namespace>(arena);

        global_namespace->name = "::";

        current_namespace = global_namespace;
    }

    void SymbolTable::enter_scope() {
        scopes.emplace_back();
    }

    void SymbolTable::exit_scope() {
        if (scopes.empty()) {
            error("Trying to exit empty scope stack");
            return;
        }

        scopes.pop_back();
    }

    bool SymbolTable::enter_namespace(const std::string& name) {
        auto it = current_namespace->children.find(name);

        if (it == current_namespace->children.end()) {
            auto ns = memory::make<Namespace>(arena);
            ns->name = name;
            ns->parent = current_namespace;

            current_namespace->children.emplace(name, std::move(ns));
        }

        current_namespace = current_namespace->children[name];
        return true;
    }

    void SymbolTable::exit_namespace() {
        if (current_namespace == nullptr || current_namespace->parent == nullptr) {
            error("Cannot exit global namespace");
            return;
        }

        current_namespace = current_namespace->parent;
    }

    Namespace* SymbolTable::resolve_namespace(const std::vector<std::string>& path) {
        Namespace* current = global_namespace;

        for (const auto& part : path) {
            auto it = current->children.find(part);
            if (it == current->children.end()) {
                return nullptr;
            }

            current = it->second;
        }

        return current;
    }

    void SymbolTable::set_current_module_ns(const std::vector<std::string>& ns) {
        current_module_ns = ns;
    }

    const std::vector<std::string>& SymbolTable::get_current_module_ns() const {
        return current_module_ns;
    }

    bool SymbolTable::declare_symbol(const std::string& name, Symbol symbol, bool preserve_owning_module) {
        if (!preserve_owning_module) {
            symbol.owning_module = current_module_ns;
        }

        if (!scopes.empty()) {
            auto& current = scopes.back().symbols;

            if (current.contains(name)) {
                return false;
            }
            symbol.scope_depth = scopes.size();
            current.emplace(name, std::move(symbol));
            return true;
        }

        auto& current = current_namespace->symbols;
        symbol.qualified_name = name;
        for (auto* ns = current_namespace; ns && ns->parent; ns = ns->parent)
            symbol.qualified_name = ns->name + "::" + symbol.qualified_name;

        if (current.contains(name)) {
            return false;
        }

        auto* sym = memory::make<Symbol>(arena, std::move(symbol));

        current.emplace(name, sym);
        return true;
    }

    bool SymbolTable::declare(const ast::VarDecl& decl) {
        return declare_symbol(decl.name, Symbol{
            decl.name,
            VarSymbol{
                decl.type,
                decl.is_mut,
                decl.value != nullptr
            },
            decl.attributes
        });
    }

    bool SymbolTable::declare(const ast::FuncArg& arg) {
        return declare_symbol(arg.name, Symbol{
            arg.name,
            FuncArgSymbol{
                arg.type,
                arg.is_mut
            },
            {}
        });
    }
    Symbol* SymbolTable::lookup_in_current_container(const std::string& name) {
        if (!scopes.empty()) {
            auto it = scopes.back().symbols.find(name);
            return it == scopes.back().symbols.end() ? nullptr : &it->second;
        }

        auto it = current_namespace->symbols.find(name);
        return it == current_namespace->symbols.end() ? nullptr : it->second;
    }

    bool SymbolTable::declare_function_impl(const std::string& name, const ast::FuncStmt& fn) {
        FuncOverload candidate;

        candidate.return_type = fn.return_type;
        candidate.is_extern = fn.is_extern;
        candidate.is_defined = fn.body != nullptr;
        candidate.is_entry = fn.is_entry;
        candidate.func_decl = fn.body ? &fn : nullptr;
        candidate.attributes = fn.attributes;

        candidate.arg_types.reserve(fn.args.size());
        for (const auto& arg : fn.args) {
            candidate.arg_types.push_back(arg.type);
        }

        Symbol* existing = lookup_in_current_container(name);

        if (!existing) {
            Symbol sym{name, FuncSymbol{{std::move(candidate)}}, fn.attributes};
            return declare_symbol(name, std::move(sym));
        }

        auto* fs = std::get_if<FuncSymbol>(&existing->data);
        if (!fs || fs->overloads.empty()) {
            // A function cannot share its name with a variable/struct/enum.
            return false;
        }

        if (auto* ov = find_overload(*fs, candidate.arg_types)) {
            // Same signature: this is either a duplicate definition or the
            // definition following a forward declaration.
            if (!types::types_equal(ov->return_type, candidate.return_type)) {
                return false;
            }
            auto is_private = [](const auto& attrs) {
                return std::any_of(attrs.begin(), attrs.end(), [](const auto& a) { return a.name == "private"; });
            };
            if (ov->is_extern != candidate.is_extern ||
                is_private(ov->attributes) != is_private(candidate.attributes)) return false;
            if (ov->is_defined && candidate.is_defined) {
                return false;
            }
            if (!ov->is_defined && candidate.is_defined) {
                ov->is_defined = true;
                ov->is_extern = candidate.is_extern;
                ov->is_entry = candidate.is_entry;
                ov->func_decl = candidate.func_decl;
                ov->attributes = candidate.attributes;
                existing->attributes = candidate.attributes;
            }
            return true;
        }

        // Different signature: a new overload of the same name.
        fs->overloads.push_back(std::move(candidate));
        return true;
    }

    bool SymbolTable::declare(const ast::FuncStmt& fn) {
        return declare_function_impl(fn.name, fn);
    }

    bool SymbolTable::declare(const ast::StructDecl& str) {
        StructSymbol sym;
        sym.qualified_name = str.name;
        for (auto* ns = current_namespace; ns && ns->parent; ns = ns->parent)
            sym.qualified_name = ns->name + "::" + sym.qualified_name;

        sym.field_names.reserve(str.fields.size());
        sym.field_types.reserve(str.fields.size());
        sym.field_attributes.reserve(str.fields.size());
        sym.field_has_default.reserve(str.fields.size());
        sym.method_names.reserve(str.fields.size());

        for (const auto& value : str.fields) {
            if (const auto* field = std::get_if<ast::StructField>(&value)) {
                bool has_init_attr = false;
                for (const auto& a : field->attributes) {
                    if (a.name == "init") { has_init_attr = true; break; }
                }
                sym.field_names.push_back(field->name);
                sym.field_types.push_back(field->type);
                sym.field_attributes.push_back(field->attributes);
                sym.field_defaults.push_back(field->default_value);
                sym.field_has_default.push_back(field->default_value != nullptr || has_init_attr);
            } else if (const auto* fn = std::get_if<ast::FuncStmt>(&value)) {
                sym.method_names.push_back(fn->name);
                for (const auto& a : fn->attributes) {
                    if (a.name == "ctor") sym.ctor_method = fn->name;
                    else if (a.name == "dtor") sym.dtor_method = fn->name;
                }
            }
        }

        if (!declare_symbol(str.name, Symbol{
            str.name,
            sym,
            str.attributes
        })) {
            return false;
        }

        // Bind the struct's methods: register each one as a function under the
        // qualified name "<struct>::<method>" so it stays resolvable without
        // colliding with free functions of the same name.
        for (const auto& value : str.fields) {
            const auto* fn = std::get_if<ast::FuncStmt>(&value);
            if (!fn) continue;

            // The semantic analyzer reports duplicate methods with a source
            // location before calling declare(); a failure here is expected.
            declare_method(str.name, *fn);
        }

        return true;
    }

    bool SymbolTable::declare_enum(const std::string& enum_name,
                                   const std::vector<std::string>& variants,
                                   const std::vector<ast::Attribute>& attrs,
                                   const ast::Type* variant_type) {
        EnumSymbol sym;
        sym.variant_names = variants;
        sym.type = variant_type;

        for (size_t i = 0; i < variants.size(); ++i) {
            if (sym.variant_symbols.contains(variants[i])) {
                continue;
            }
            Symbol vsym{variants[i], VarSymbol{variant_type, false, true, static_cast<int64_t>(i)}, attrs};
            vsym.owning_module = current_module_ns;
            auto* ptr = memory::make<Symbol>(arena, std::move(vsym));
            sym.variant_symbols.emplace(variants[i], ptr);
        }

        if (!declare_symbol(enum_name, Symbol{enum_name, std::move(sym), attrs})) {
            return false;
        }

        return true;
    }

    bool SymbolTable::declare_method(const std::string& struct_name, const ast::FuncStmt& fn) {
        return declare_function_impl(struct_name + "::" + fn.name, fn);
    }

    bool SymbolTable::declare_struct(
        const std::string& name,
        const std::vector<std::pair<std::string, const ast::Type*>>& fields,
        const std::vector<ast::Attribute>& attrs,
        const std::vector<std::vector<ast::Attribute>>& field_attrs,
        const std::vector<bool>& field_has_default
    ) {
        StructSymbol sym;
        sym.field_names.reserve(fields.size());
        sym.field_types.reserve(fields.size());
        sym.field_attributes = field_attrs;
        sym.field_has_default = field_has_default;
        if (sym.field_has_default.size() != fields.size()) {
            sym.field_has_default.assign(fields.size(), false);
        }
        for (const auto& [fname, ftype] : fields) {
            sym.field_names.push_back(fname);
            sym.field_types.push_back(ftype);
        }
        return declare_symbol(name, Symbol{name, sym, attrs});
    }

    bool SymbolTable::declare_struct_global(
        const std::string& name,
        const std::vector<std::pair<std::string, const ast::Type*>>& fields,
        const std::vector<ast::Attribute>& attrs,
        const std::vector<std::vector<ast::Attribute>>& field_attrs,
        const std::vector<bool>& field_has_default
    ) {
        StructSymbol sym;
        sym.field_names.reserve(fields.size());
        sym.field_types.reserve(fields.size());
        sym.field_attributes = field_attrs;
        sym.field_has_default = field_has_default;
        if (sym.field_has_default.size() != fields.size()) {
            sym.field_has_default.assign(fields.size(), false);
        }
        for (const auto& [fname, ftype] : fields) {
            sym.field_names.push_back(fname);
            sym.field_types.push_back(ftype);
        }

        // Walk to root namespace to ensure lookup from any scope can find it
        Namespace* saved = current_namespace;
        while (current_namespace->parent) {
            current_namespace = current_namespace->parent;
        }
        Symbol symbol{name, std::move(sym), attrs};
        symbol.owning_module = current_module_ns;
        const auto suffix = name.find('$');
        if (suffix != std::string::npos) {
            if (const auto* generic = lookup_qualified(support::split_path(name.substr(0, suffix))))
                symbol.owning_module = generic->owning_module;
        }
        auto& current = current_namespace->symbols;
        if (current.contains(name)) {
            current_namespace = saved;
            return false;
        }
        auto* sym_ptr = memory::make<Symbol>(arena, std::move(symbol));
        current.emplace(name, sym_ptr);
        current_namespace = saved;
        return true;
    }

    bool SymbolTable::declare_struct_in_ns(
        const std::vector<std::string>& ns_path,
        const std::string& name,
        const std::vector<std::pair<std::string, const ast::Type*>>& fields,
        const std::vector<ast::Attribute>& attrs,
        const std::vector<std::vector<ast::Attribute>>& field_attrs,
        const std::vector<bool>& field_has_default
    ) {
        StructSymbol sym;
        sym.field_names.reserve(fields.size());
        sym.field_types.reserve(fields.size());
        sym.field_attributes = field_attrs;
        sym.field_has_default = field_has_default;
        if (sym.field_has_default.size() != fields.size()) {
            sym.field_has_default.assign(fields.size(), false);
        }
        for (const auto& [fname, ftype] : fields) {
            sym.field_names.push_back(fname);
            sym.field_types.push_back(ftype);
        }

        Namespace* saved = current_namespace;
        current_namespace = global_namespace;
        for (const auto& part : ns_path) {
            auto it = current_namespace->children.find(part);
            if (it == current_namespace->children.end()) {
                current_namespace = saved;
                return false;
            }
            current_namespace = it->second;
        }
        Symbol symbol{name, std::move(sym), attrs};
        symbol.owning_module = current_module_ns;
        auto& current = current_namespace->symbols;
        if (current.contains(name)) {
            current_namespace = saved;
            return false;
        }
        auto* sym_ptr = memory::make<Symbol>(arena, std::move(symbol));
        current.emplace(name, sym_ptr);
        current_namespace = saved;
        return true;
    }

    void SymbolTable::import_namespace(Namespace* ns) {
        auto& imports = scopes.empty() ? current_namespace->imports : scopes.back().imports;
        if (std::find(imports.begin(), imports.end(), ns) == imports.end()) imports.push_back(ns);
    }

    Symbol* SymbolTable::lookup(const std::string& name) {
        for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope) {
            auto it = scope->symbols.find(name);
            if (it != scope->symbols.end()) return &it->second;
        }

        Namespace* ns = current_namespace;

        while (ns != nullptr) {
            auto it = ns->symbols.find(name);
            if (it != ns->symbols.end()) {
                return it->second;
            }

            ns = ns->parent;
        }

        auto imported_symbol = [&](const std::vector<Namespace*>& imports) -> Symbol* {
            for (auto* imported : imports) {
                auto it = imported->symbols.find(name);
                if (it != imported->symbols.end()) return it->second;
            }
            return nullptr;
        };
        for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope) {
            if (auto* sym = imported_symbol(scope->imports)) return sym;
        }
        for (ns = current_namespace; ns; ns = ns->parent) {
            if (auto* sym = imported_symbol(ns->imports)) return sym;
            if (ns->module) break;
        }
        return nullptr;
    }

    StructSymbol* SymbolTable::struct_info(const ast::Type* type) {
        if (!type || type->kind != ast::TypeKind::Struct) return nullptr;
        if (auto* sym = lookup(type->struct_name)) {
            if (auto* ss = std::get_if<StructSymbol>(&sym->data)) return ss;
        }
        const auto path = support::split_path(type->struct_name);
        for (auto* ns = current_namespace; ns; ns = ns->parent) {
            auto* target = ns;
            for (size_t i = 0; i + 1 < path.size(); ++i) {
                auto it = target->children.find(path[i]);
                if (it == target->children.end()) {
                    target = nullptr;
                    break;
                }
                target = it->second;
            }
            if (!target) continue;
            auto it = target->symbols.find(path.back());
            if (it != target->symbols.end()) return std::get_if<StructSymbol>(&it->second->data);
        }
        return nullptr;
    }

    bool SymbolTable::has_lifecycle(const ast::Type* type, bool destruction_only) {
        auto* ss = struct_info(type);
        if (!ss) return false;
        if (!ss->dtor_method.empty() || (!destruction_only && !ss->ctor_method.empty())) return true;
        for (auto* field : ss->field_types) {
            if (has_lifecycle(field, destruction_only)) return true;
        }
        return false;
    }

    Symbol* SymbolTable::lookup_qualified(const std::vector<std::string>& path) {
        if (path.empty()) {
            return nullptr;
        }

        Namespace* current = global_namespace;

        for (size_t i = 0; i + 1 < path.size(); ++i) {
            auto it = current->children.find(path[i]);
            if (it == current->children.end()) {
                return nullptr;
            }

            current = it->second;
        }

        auto it = current->symbols.find(path.back());
        if (it == current->symbols.end()) {
            return nullptr;
        }

        return it->second;
    }
    Symbol* SymbolTable::lookup_current_namespace(const std::string& name) {
        auto it = current_namespace->symbols.find(name);

        if (it == current_namespace->symbols.end()) {
            return nullptr;
        }

        return it->second;
    }

    bool SymbolTable::declare_symbol_in_namespace(const std::vector<std::string>& ns_path,
                                                   const std::string& name, Symbol symbol) {
        symbol.owning_module = current_module_ns;

        Namespace* ns = create_namespace_path(ns_path);

        if (ns->symbols.contains(name)) {
            return false;
        }

        auto* sym = memory::make<Symbol>(arena, std::move(symbol));
        ns->symbols.emplace(name, sym);
        return true;
    }

    void SymbolTable::mark_initialized(const std::string& name) {
        auto* sym = lookup(name);

        if (!sym) {
            error("There is no declared variable: " + name);
            return;
        }

        std::visit([&](auto& s) {
            using T = std::decay_t<decltype(s)>;

            if constexpr (std::is_same_v<T, VarSymbol>) {
                s.is_initialized = true;
            } else {
                error("Symbol is not a variable: " + name);
            }
        }, sym->data);
    }
    Namespace* SymbolTable::create_namespace_path(const std::vector<std::string>& path) {
        Namespace* current = global_namespace;

        for (const auto& part : path) {
            auto it = current->children.find(part);

            if (it == current->children.end()) {
                auto* ns = memory::make<Namespace>(arena);

                ns->name = part;
                ns->parent = current;

                current->children.emplace(part, ns);

                current = ns;
            } else {
                current = it->second;
            }
        }

        return current;
    }

}
