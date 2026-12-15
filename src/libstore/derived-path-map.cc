#include "nix/store/derived-path-map.hh"
#include "nix/util/fun.hh"
#include "nix/util/util.hh"

namespace nix {

template<typename V>
typename DerivedPathMap<V>::ChildNode & DerivedPathMap<V>::ensureSlot(const SingleDerivedPath & k)
{
    fun<ChildNode &(const SingleDerivedPath &)> initIter = [&](const auto & k) -> auto & {
        return std::visit(
            overloaded{
                [&](const SingleDerivedPath::Opaque & bo) -> auto & {
                    /* The root of a chain with outputs under it is a
                       derivation; anything else is a caller error,
                       which the conversion reports. */
                    // will not overwrite if already there
                    return map[DerivationPath::require(bo.path)];
                },
                [&](const SingleDerivedPath::Built & bfd) -> auto & {
                    auto & n = initIter(*bfd.drvPath);
                    return n.childMap[bfd.output];
                },
            },
            k.raw());
    };
    return initIter(k);
}

template<typename V>
typename DerivedPathMap<V>::ChildNode * DerivedPathMap<V>::findSlot(const SingleDerivedPath & k)
{
    fun<ChildNode *(const SingleDerivedPath &)> initIter = [&](const auto & k) {
        return std::visit(
            overloaded{
                [&](const SingleDerivedPath::Opaque & bo) -> ChildNode * {
                    auto key = DerivationPath::tryFrom(bo.path);
                    if (!key)
                        return nullptr;
                    auto it = map.find(*key);
                    return it != map.end() ? &it->second : nullptr;
                },
                [&](const SingleDerivedPath::Built & bfd) -> ChildNode * {
                    auto * n = initIter(*bfd.drvPath);
                    if (!n)
                        return nullptr;

                    auto it = n->childMap.find(bfd.output);
                    return it != n->childMap.end() ? &it->second : nullptr;
                },
            },
            k.raw());
    };
    return initIter(k);
}

/* Whether a node's value still holds a goal: a map of goals for the
   derivation trampoline goals, a single goal for the others. */
template<typename T>
static bool valueNonEmpty(const T & value)
{
    return !value.empty();
}

template<typename T>
static bool valueNonEmpty(const std::weak_ptr<T> & value)
{
    return !value.expired();
}

/* A node is still live if it holds a goal or has children. */
template<typename ChildNode>
static bool childNodeNonEmpty(const ChildNode & node)
{
    return valueNonEmpty(node.value) || !node.childMap.empty();
}

template<typename V>
void DerivedPathMap<V>::removeSlot(const SingleDerivedPath & k, fun<bool(ChildNode &)> callback)
{
    auto removeIter = [&map =
                           map](this auto & self, const SingleDerivedPath & k, fun<bool(ChildNode &)> onNode) -> void {
        std::visit(
            overloaded{
                [&](const SingleDerivedPath::Opaque & bo) {
                    auto key = DerivationPath::tryFrom(bo.path);
                    if (!key)
                        return;
                    if (auto it = map.find(*key); it != map.end() && !onNode(it->second))
                        map.erase(it);
                },
                [&](const SingleDerivedPath::Built & bfd) {
                    self(*bfd.drvPath, [&](ChildNode & parent) -> bool {
                        auto it = parent.childMap.find(bfd.output);
                        if (it == parent.childMap.end())
                            return childNodeNonEmpty(parent);
                        if (!onNode(it->second))
                            parent.childMap.erase(it);
                        return childNodeNonEmpty(parent);
                    });
                },
            },
            k.raw());
    };

    removeIter(k, [&](ChildNode & node) -> bool { return callback(node) || !node.childMap.empty(); });
}

} // namespace nix

// instantiations

#include "nix/store/build/derivation-trampoline-goal.hh"
#include "nix/store/build/derived-build-trace-entry-substitution-goal.hh"
#include "nix/store/build/derived-build-trace-entry-goal.hh"

namespace nix {

template<>
bool DerivedPathMap<StringSet>::ChildNode::operator==(const DerivedPathMap<StringSet>::ChildNode &) const noexcept =
    default;

// TODO libc++ 16 (used by darwin) missing `std::map::operator <=>`, can't do yet.
#if 0
template<>
std::strong_ordering DerivedPathMap<StringSet>::ChildNode::operator <=> (
    const DerivedPathMap<StringSet>::ChildNode &) const noexcept = default;
#endif

template struct DerivedPathMap<StringSet>::ChildNode;
template struct DerivedPathMap<StringSet>;

template struct DerivedPathMap<std::map<OutputsSpec, std::weak_ptr<DerivationTrampolineGoal>>>;
template struct DerivedPathMap<std::weak_ptr<DerivedBuildTraceEntrySubstitutionGoal>>;
template struct DerivedPathMap<std::weak_ptr<DerivedBuildTraceEntryGoal>>;

}; // namespace nix
