#pragma once

#include "global_types.h"
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

class DatabaseCatalog
{
public:
    explicit DatabaseCatalog(const char *directory);
    bool configured() const { return !_root.empty(); }
    static bool valid(std::string_view name);
    std::filesystem::path lookup(std::string_view name) const;
    success_is_true create(std::string_view name) const;
    success_is_true remove(std::string_view name) const;
    success_is_true list(std::vector<std::string> &names) const;

private:
    bool privateRoot() const;
    std::filesystem::path path(std::string_view name) const;
    std::filesystem::path _root;
};
