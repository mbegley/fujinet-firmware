#pragma once

#include "global_types.h"
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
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
    static constexpr size_t scanLimit = 128;
    success_is_true list(std::vector<std::string> &names, size_t limit = SIZE_MAX) const;

    struct Summary
    {
        int64_t bytes = -1;
        int tables = -1;
    };
    static Summary summary(const std::filesystem::path &file);
    bool available(std::string_view name, bool creating, bool rename = false) const;
    bool privateRoot() const;
    void protect(std::string path)
    {
        if (!path.empty())
            _aliases.push_back(std::move(path));
    }
    std::function<bool(std::string_view)> peerOwns;
    std::function<std::optional<Change>(std::string_view, bool)> lifecycle;
    std::function<bool(std::string_view)> protectedName;
    bool reserved(std::string_view name) const;

private:
    std::vector<std::filesystem::path> _aliases;
    std::filesystem::path probe(std::string_view name, bool metadataOnly) const;
    bool eligible(std::string_view name, bool creating) const;
    std::filesystem::path path(std::string_view name) const;
    std::filesystem::path _root;
};
