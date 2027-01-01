#include "nix/util/memory-source-accessor.hh"
#include "nix/util/nar-accessor.hh"
#include "nix/util/json-utils.hh"

#include <nlohmann/json.hpp>

namespace nlohmann {

// file::Regular<RegularContents>
template<>
nix::MemorySourceAccessor::File::Regular
adl_serializer<nix::MemorySourceAccessor::File::Regular>::from_json(const json & json)
{
    using namespace nix;
    auto & obj = getObject(json);
    return {
        .executable = getBoolean(valueAt(obj, "executable")),
        .contents = getString(valueAt(obj, "contents")),
    };
}

template<>
void adl_serializer<nix::MemorySourceAccessor::File::Regular>::to_json(
    json & json, const nix::MemorySourceAccessor::File::Regular & r)
{
    json = {
        {"executable", r.executable},
        {"contents", r.contents},
    };
}

template<>
nix::NarListing::Regular adl_serializer<nix::NarListing::Regular>::from_json(const json & json)
{
    using namespace nix;
    auto & obj = getObject(json);
    auto * execPtr = optionalValueAt(obj, "executable");
    auto * sizePtr = optionalValueAt(obj, "size");
    auto * offsetPtr = optionalValueAt(obj, "narOffset");
    return NarListing::Regular{
        .executable = execPtr ? getBoolean(*execPtr) : false,
        .contents{
            .fileSize = ptrToOwned<uint64_t>(sizePtr),
            .narOffset = ptrToOwned<uint64_t>(offsetPtr).and_then(
                [](auto v) { return v != 0 ? std::optional{v} : std::nullopt; }),
        },
    };
}

template<>
void adl_serializer<nix::NarListing::Regular>::to_json(json & j, const nix::NarListing::Regular & r)
{
    if (r.contents.fileSize)
        j["size"] = *r.contents.fileSize;
    j["executable"] = r.executable;
    if (r.contents.narOffset)
        j["narOffset"] = *r.contents.narOffset;
}

template<typename Child>
void adl_serializer<nix::file::DirectoryT<Child>>::to_json(json & j, const nix::file::DirectoryT<Child> & d)
{
    /* By hand, since a map with non-string keys would otherwise become
       an array of pairs. */
    auto & entries = j["entries"] = json::object();
    for (auto & [name, child] : d.entries)
        entries[name.str()] = child;
}

template<typename Child>
nix::file::DirectoryT<Child> adl_serializer<nix::file::DirectoryT<Child>>::from_json(const json & json)
{
    using namespace nix;
    auto & obj = getObject(json);
    nix::file::DirectoryT<Child> d;
    for (auto & [name, child] : getObject(valueAt(obj, "entries")))
        d.entries.emplace(Filename::fromStringThrowing(name), child.get<Child>());
    return d;
}

// file::Symlink
nix::file::Symlink adl_serializer<nix::file::Symlink>::from_json(const json & json)
{
    using namespace nix;
    auto & obj = getObject(json);
    return {
        .target = getString(valueAt(obj, "target")),
    };
}

void adl_serializer<nix::file::Symlink>::to_json(json & json, const nix::file::Symlink & s)
{
    json = {
        {"target", s.target},
    };
}

// file::Opaque
nix::file::Opaque adl_serializer<nix::file::Opaque>::from_json(const json &)
{
    return {};
}

void adl_serializer<nix::file::Opaque>::to_json(json & j, const nix::file::Opaque &)
{
    j = nlohmann::json::object();
}

// file::VariantT<RegularContents, recur> - generic implementation
template<typename RegularContents, bool recur>
void adl_serializer<nix::file::VariantT<RegularContents, recur>>::to_json(
    json & j, const nix::file::VariantT<RegularContents, recur> & val)
{
    using namespace nix;
    using Variant = file::VariantT<RegularContents, recur>;
    j = nlohmann::json::object();
    std::visit(
        overloaded{
            [&](const typename Variant::Regular & r) {
                j = r;
                j["type"] = "regular";
            },
            [&](const typename Variant::Directory & d) {
                j = d;
                j["type"] = "directory";
            },
            [&](const typename Variant::Symlink & s) {
                j = s;
                j["type"] = "symlink";
            },
        },
        val.raw);
}

template<typename RegularContents, bool recur>
nix::file::VariantT<RegularContents, recur>
adl_serializer<nix::file::VariantT<RegularContents, recur>>::from_json(const json & json)
{
    using namespace nix;
    using Variant = file::VariantT<RegularContents, recur>;
    auto & obj = getObject(json);
    auto type = getString(valueAt(obj, "type"));
    if (type == "regular")
        return static_cast<typename Variant::Regular>(json);
    if (type == "directory")
        return static_cast<typename Variant::Directory>(json);
    if (type == "symlink")
        return static_cast<typename Variant::Symlink>(json);
    else
        throw Error("unknown type of file '%s'", type);
}

// Explicit instantiations for VariantT types we use
template struct adl_serializer<nix::MemorySourceAccessor::File>;
template struct adl_serializer<nix::NarListing>;
template struct adl_serializer<nix::ShallowNarListing>;

// MemorySourceAccessor
nix::MemorySourceAccessor adl_serializer<nix::MemorySourceAccessor>::from_json(const json & json)
{
    nix::MemorySourceAccessor res;
    res.root = json;
    return res;
}

void adl_serializer<nix::MemorySourceAccessor>::to_json(json & json, const nix::MemorySourceAccessor & val)
{
    json = val.root;
}

} // namespace nlohmann
