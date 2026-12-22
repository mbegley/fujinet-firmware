#pragma once

#include "global_types.h"
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

class DatabaseCatalog
{
public:
    explicit DatabaseCatalog(const char *directory);
    bool configured() const { return !_root.empty(); }
    static bool valid(std::string_view name);
    std::filesystem::path lookup(std::string_view name) const;
    enum class Change { Complete, Rejected, Limit, Uncertain };
    Change create(std::string_view name) const;
    Change remove(std::string_view name) const;
    success_is_true list(std::vector<std::string> &names) const;

    bool privateRoot() const;
    void protect(std::string path)
    {
        if (!path.empty())
            _aliases.push_back(std::move(path));
    }
    std::function<bool(std::string_view)> peerOwns;
    bool reserved(std::string_view name) const;

private:
    std::vector<std::filesystem::path> _aliases;
    bool eligible(std::string_view name, bool creating) const;
    std::filesystem::path path(std::string_view name) const;
    std::filesystem::path _root;
};
