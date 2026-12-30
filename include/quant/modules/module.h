#pragma once

#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

#include "quant/frontend/ast.h"
#include "quant/semantic/symbol_table.h"
#include "quant/support/alloc.h"
#include "utils/errors.h"

namespace quant {
struct CompilerContext;
}

namespace quant::modules {

namespace fs = std::filesystem;

struct Module;

struct Dependency {
    Module* module;
    const ast::Stmt* load;
};

struct SourceUnit {
    std::string key;
    fs::path path;
    std::vector<ast::Stmt*> ast;
    std::vector<Dependency> dependencies;
};

struct Module {
    std::string name;
    std::vector<SourceUnit*> units;
    std::vector<ast::Stmt*> ast;                // merged AST
    std::vector<ast::Attribute> attributes;
    std::vector<std::string> namespace_path;
    std::vector<Dependency> dependencies;           // resolved dependencies
    symb_t::Namespace* ns = nullptr;

    bool analyzed = false;
    bool had_parse_errors = false;
};

class ModuleManager {
public:
    explicit ModuleManager(::quant::CompilerContext& ctx);

    Module* load_entry(const fs::path& path);
    Module* load_module(const fs::path& path);

    // Load module source from memory. Used by tooling (qud/lsp) that receives
    // the current buffer via stdin instead of a file on disk.
    Module* load_source(const std::string& name, const std::string& source,
                        const fs::path& disk_path = {});

    // Load a std:: module from the stdlib embedded into the binary.
    // Returns nullptr if the module is not found in the embedded table.
    Module* load_embedded(const std::string& imp);

    void build_graph(Module* entry);

    const std::vector<Module*>& ordered_modules() const;

private:
    std::filesystem::path entry_dir;
    Module* build_module(const std::string& file_key,
                         const std::string& display_path,
                         const std::string& source,
                         const fs::path& disk_path);
    Module* load_embedded_file(const std::string& rel_path, const std::string& source);
    Module* load_embedded_module(const std::string& imp);

    Module* resolve_load(const std::string& name, const fs::path& source);
    Module* load_directory(const fs::path& dir, const std::string& name, Module* primary, const fs::path& root);
    std::vector<SourceUnit*> pending;
    void topo_sort();

    CompilerContext& ctx;
    // Key: module name (e.g. "std::io")
    std::unordered_map<std::string, Module*> modules;
    // Key: canonical file path — for dedup
    std::unordered_map<std::string, Module*> loaded_files;
    std::vector<Module*> ordered;
};

} // namespace quant::modules
