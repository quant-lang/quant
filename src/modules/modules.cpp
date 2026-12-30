#include "quant/modules/module.h"
#include "quant/support/compiler_context.h"
#include "quant/frontend/lexer.h"
#include "quant/frontend/parser.h"
#include "quant/support/symbol_path.h"
#include "quant_std_embedded.h"
#include "utils/file_manager.h"
#include "utils/logger.h"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <unordered_set>
#include <vector>

namespace quant::modules {

namespace fs = std::filesystem;

namespace {

std::vector<std::string> module_namespace_from_path(const fs::path& path, const fs::path& root) {
    fs::path canon = fs::weakly_canonical(path);
    fs::path rel = fs::relative(canon, root);
    rel.replace_extension();

    std::vector<std::string> out;
    for (const auto& part : rel) {
        out.push_back(part.string());
    }
    return out;
}

bool declares_module(CompilerContext& ctx, const std::string& source, const std::string& name) {
    lx::Lexer lexer(source, ctx);
    for (;;) {
        const auto token = lexer.next_token();
        if (token.type == TOKEN_EOF || token.type == TOKEN_ILLEGAL) return false;
        if (token.type == TOKEN_MODULE) return lexer.next_token().text == name;
    }
}

std::string module_name_to_rel_path(const std::string& name) {
    std::string out;
    size_t start = 0;
    while (true) {
        size_t sep = name.find("::", start);
        if (sep == std::string::npos) {
            out += name.substr(start);
            break;
        }
        out += name.substr(start, sep - start);
        out += '/';
        start = sep + 2;
    }
    return out;
}

bool valid_load_path(const std::string& name) {
    const auto path = module_name_to_rel_path(name);
    if (path.empty() || path.front() == '/' || path.back() == '/' ||
        path.find(':') != std::string::npos || path.find("//") != std::string::npos) return false;
    const fs::path rel(path);
    if (rel.filename() == "." || rel.filename() == "..") return false;
    if (name.starts_with("./") || name.starts_with("../")) return true;
    return std::find(rel.begin(), rel.end(), "..") == rel.end();
}

void check_search_root(const fs::path& path, const fs::path& root) {
    if (root.empty()) return;
    const auto rel = fs::relative(path, root);
    if (rel.empty() || *rel.begin() == "..")
        throw fs::filesystem_error("Module outside search root", path, root,
                                   std::make_error_code(std::errc::invalid_argument));
}

} // namespace

ModuleManager::ModuleManager(CompilerContext& ctx_)
    : ctx(ctx_) {}

Module* ModuleManager::load_entry(const fs::path& path) {
    fs::path abs = fs::absolute(path);
    if (!fs::exists(abs)) {
        ctx.errors.add("entry file not found: " + abs.string());
        return nullptr;
    }
    entry_dir = fs::weakly_canonical(abs).parent_path();
    return load_module(abs);
}
Module* ModuleManager::load_module(const fs::path& path) {
    fs::path canon = fs::weakly_canonical(path);
    std::string file_key = canon.string();

    // Already loaded this file → return its module
    if (auto it = loaded_files.find(file_key); it != loaded_files.end()) {
        return it->second;
    }

    std::string source = utils::io::read_file(canon);
    return build_module(file_key, canon.string(), source, canon);
}

Module* ModuleManager::load_source(const std::string& name, const std::string& source, const fs::path& disk_path) {
    std::string file_key = disk_path.empty() ? name : fs::weakly_canonical(disk_path).string();
    if (auto it = loaded_files.find(file_key); it != loaded_files.end()) {
        return it->second;
    }
    if (!disk_path.empty()) {
        entry_dir = fs::weakly_canonical(disk_path).parent_path();
    }
    return build_module(file_key, name, source, disk_path);
}

Module* ModuleManager::load_embedded(const std::string& imp) {
    return load_embedded_module(imp);
}

Module* ModuleManager::load_embedded_file(const std::string& rel_path, const std::string& source) {
    const std::string file_key = "<embedded>:" + rel_path;
    if (auto it = loaded_files.find(file_key); it != loaded_files.end()) {
        return it->second;
    }
    return build_module(file_key, rel_path, source, {});
}

Module* ModuleManager::load_embedded_module(const std::string& imp) {
    const auto& table = embedded_std::std_modules();
    if (table.empty()) return nullptr;

    const std::string rest = imp.rfind("std::", 0) == 0 ? imp.substr(5) : imp;

    const fs::path rel = module_name_to_rel_path(rest) + ".qu";
    for (const std::string& root : {std::string(ctx.target->stdlib_root()), std::string("std")}) {
        if (root.empty()) continue;
        const auto primary = (root / rel).generic_string();
        const auto dir = (root / rel.parent_path() / rel.stem()).generic_string();
        std::vector<std::pair<std::string, const std::string*>> keys;
        for (const auto& [key, src] : table) {
            if (key == primary || (fs::path(key).parent_path().generic_string() == dir &&
                                    declares_module(ctx, src, imp)))
                keys.emplace_back(key, &src);
        }
        if (keys.empty()) continue;
        std::sort(keys.begin(), keys.end());
        Module* found = nullptr;
        for (const auto& [key, src] : keys) {
            auto* module = load_embedded_file(key, *src);
            if (module && module->name == imp) found = module;
        }
        if (found) return found;
    }
    return nullptr;
}

Module* ModuleManager::build_module(const std::string& file_key,
                                    const std::string& display_path,
                                    const std::string& source,
                                    const fs::path& disk_path) {
    // Read and split into lines
    std::vector<std::string> lines;
    {
        size_t pos = 0;
        while (pos < source.size()) {
            size_t end = source.find('\n', pos);
            if (end == std::string::npos) {
                lines.push_back(source.substr(pos));
                break;
            }
            lines.push_back(source.substr(pos, end - pos));
            pos = end + 1;
        }
    }
    ctx.srcloc.file = display_path;
    ctx.srcloc.line = 1;
    ctx.srcloc.column = 1;

    ctx.errors.add_source(display_path, SourceFile{std::move(lines)});

    size_t parse_errors_before = ctx.errors.parse_errors();
    lx::Lexer lex(std::string(source), ctx);
    ps::Parser parser(lex, ctx);
    auto ast = parser.parse();
    bool file_had_parse_errors = ctx.errors.parse_errors() > parse_errors_before;

    // Extract module name from declaration (or fallback to path)
    std::string module_name;
    std::vector<std::string> namespace_path;
    std::vector<ast::Attribute> mod_attrs;

    ast::ModuleDecl* mod_decl = nullptr;
    for (auto* stmt : ast) {
        if (!stmt) continue;
        if (auto* decl = std::get_if<ast::ModuleDecl>(&stmt->kind)) {
            if (mod_decl) ctx.errors.add(stmt->loc, "Multiple module declarations in one source file");
            else mod_decl = decl;
        }
    }

    if (mod_decl) {
        module_name = mod_decl->name;
        mod_attrs = mod_decl->attributes;

        namespace_path = support::split_path(module_name);
        if (module_name.empty() || support::join_namespace(namespace_path) != module_name ||
            std::find(namespace_path.begin(), namespace_path.end(), "") != namespace_path.end()) {
            ctx.errors.add("Invalid module name in " + display_path);
            return nullptr;
        }
    } else if (!disk_path.empty()) {
        namespace_path = module_namespace_from_path(disk_path, ctx.root_path);
        module_name = support::join_namespace(namespace_path);
    } else {
        ctx.errors.add("embedded module has no module declaration: " + display_path);
        return nullptr;
    }

    auto*& mod = modules[module_name];
    if (!mod) {
        mod = memory::make_default<Module>(ctx.module_arena);
        mod->name = module_name;
        mod->namespace_path = namespace_path;
        mod->ns = ctx.symbols.create_namespace_path(namespace_path);
        mod->ns->module = true;
    }
    auto* unit = memory::make_default<SourceUnit>(ctx.module_arena);
    unit->key = file_key;
    unit->path = disk_path;
    unit->ast = std::move(ast);
    mod->units.push_back(unit);
    pending.push_back(unit);
    mod->attributes.insert(mod->attributes.end(), mod_attrs.begin(), mod_attrs.end());
    mod->had_parse_errors = mod->had_parse_errors || file_had_parse_errors;

    loaded_files.emplace(file_key, mod);
    return mod;
}

void ModuleManager::topo_sort() {
    ordered.clear();

    std::unordered_set<Module*> visited;
    std::unordered_set<Module*> stack;

    std::function<void(Module*)> dfs = [&](Module* mod) {
        if (!mod) return;

        if (visited.find(mod) != visited.end()) return;

        stack.insert(mod);
        for (const auto& dep : mod->dependencies) {
            if (stack.contains(dep.module)) {
                ctx.errors.add(dep.load->loc, "cyclic dependency detected: " + mod->name + " loads " + dep.module->name);
                continue;
            }
            dfs(dep.module);
        }

        stack.erase(mod);
        visited.insert(mod);
        ordered.push_back(mod);
    };

    // Collect roots (sorted for determinism)
    std::vector<Module*> roots;
    roots.reserve(modules.size());
    for (auto& [_, mod] : modules) {
        if (mod) roots.push_back(mod);
    }
    std::sort(roots.begin(), roots.end(),
        [](Module* a, Module* b) { return a->name < b->name; });

    for (Module* mod : roots) {
        dfs(mod);
    }

}

Module* ModuleManager::load_directory(const fs::path& dir, const std::string& name,
                                      Module* primary, const fs::path& root) {
    if (!fs::is_directory(dir)) return primary;
    check_search_root(dir, root);
    std::vector<fs::path> paths;
    for (const auto& file : fs::directory_iterator(dir)) {
        if (file.path().extension() == ".qu" && file.is_regular_file())
            paths.push_back(fs::weakly_canonical(file.path()));
    }
    std::sort(paths.begin(), paths.end());
    for (const auto& path : paths) {
        check_search_root(path, root);
        const auto key = path.string();
        if (auto it = loaded_files.find(key); it != loaded_files.end()) {
            if (it->second->name == name) primary = it->second;
            continue;
        }
        const auto src = utils::io::read_file(path);
        if (declares_module(ctx, src, name))
            primary = build_module(key, key, src, path);
    }
    return primary;
}

Module* ModuleManager::resolve_load(const std::string& name, const fs::path& source) {
    const bool standard = name.starts_with("std::");
    if (standard) {
        if (auto* m = load_embedded_module(name)) return m;
    }

    const bool relative = name.starts_with("./") || name.starts_with("../");
    auto search = [&](const fs::path& base, const fs::path& rel) -> Module* {
        if (base.empty()) return nullptr;
        const auto file = base / rel;
        const auto dir = file.parent_path() / file.stem();
        Module* primary = nullptr;
        if (fs::is_regular_file(file)) {
            if (!relative) check_search_root(file, base);
            primary = load_module(file);
            if (primary && primary->name != name) return primary;
        }
        if (relative) return primary;
        return load_directory(dir, name, primary, base);
    };
    const auto override_root = ctx.target->stdlib_root();
    if (standard && !override_root.empty()) {
        if (auto* m = search(ctx.root_path / override_root, module_name_to_rel_path(name.substr(5)) + ".qu")) return m;
    }

    const auto rel = module_name_to_rel_path(name) + ".qu";
    std::vector<fs::path> bases;
    if (!source.empty()) bases.push_back(source.parent_path());
    if (!relative) {
        bases.push_back(entry_dir);
        bases.push_back(ctx.root_path);
        bases.push_back(fs::current_path());
    }
    for (const auto& base : bases) {
        if (auto* m = search(base, rel)) return m;
    }
    return nullptr;
}

void ModuleManager::build_graph(Module* entry) {
    if (!entry) return;
    // Loading a part can append more units, including parts of its own module.
    for (size_t i = 0; i < pending.size(); ++i) {
        auto* unit = pending[i];
        for (const auto* stmt : unit->ast) {
            if (!stmt) continue;
            const auto* load = std::get_if<ast::LoadStmt>(&stmt->kind);
            if (!load) continue;
            auto name = load->module;
            std::replace(name.begin(), name.end(), '\\', '/');
            if (!valid_load_path(name)) {
                ctx.errors.add(stmt->loc, "Invalid module path: " + name);
                continue;
            }
            try {
                auto* dep = resolve_load(name, unit->path);
                if (!dep) ctx.errors.add(stmt->loc, "Unknown imported module: " + name);
                else unit->dependencies.push_back({dep, stmt});
            } catch (const fs::filesystem_error& e) {
                ctx.errors.add(stmt->loc, "Cannot load " + name + ": " + e.what());
            }
        }
    }

    for (auto& [name, mod] : modules) {
        std::sort(mod->units.begin(), mod->units.end(), [](const auto* a, const auto* b) {
            return a->key < b->key;
        });
        std::unordered_set<Module*> seen;
        for (const auto* unit : mod->units) {
            mod->ast.insert(mod->ast.end(), unit->ast.begin(), unit->ast.end());
            for (const auto& dep : unit->dependencies) {
                if (dep.module != mod && seen.insert(dep.module).second) mod->dependencies.push_back(dep);
            }
        }
    }
    topo_sort();
}

const std::vector<Module*>& ModuleManager::ordered_modules() const {
    return ordered;
}

} // namespace quant::modules
