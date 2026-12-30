#pragma once
///@file

#include "nix/util/types.hh"
#include "nix/util/source-path.hh"
#include "nix/fetchers/fetchers.hh"

namespace nix {
class Store;
}

namespace nix::fetchers {

struct Registry
{
    enum RegistryType {
        Flag = 0,
        User = 1,
        System = 2,
        Global = 3,
        Custom = 4,
    };

    RegistryType type;

    struct Entry
    {
        Input from, to;
        Attrs extraAttrs;
        bool exact = false;
    };

    std::vector<Entry> entries;

    Registry(RegistryType type)
        : type{type}
    {
    }

    void write(const std::filesystem::path & path);

    void add(const Input & from, const Input & to, const Attrs & extraAttrs);

    void remove(const Input & input);
};

typedef std::vector<ref<Registry>> Registries;

ref<Registry> getUserRegistry(const Settings & settings);

ref<Registry> getCustomRegistry(const Settings & settings, const std::filesystem::path & p);

std::filesystem::path getUserRegistryPath();

Registries getRegistries(const Settings & settings, Store & store);

void overrideRegistry(const Input & from, const Input & to, const Attrs & extraAttrs);

enum class UseRegistries : int {
    No,
    All,
    Limited, // global and flag registry only
};

/**
 * Rewrite an input using the registries.
 *
 * `useRegistries` can be used to restrict the use of registries
 * beyond its setting. I.e. disabling registry access through
 * the settings takes precedence over the value of the `useRegistries` argument.
 *
 * With the use of registries disabled, indirect inputs cause an error.
 */
std::pair<Input, Attrs>
lookupInRegistries(const Settings & settings, Store & store, const Input & input, UseRegistries useRegistries);

} // namespace nix::fetchers
