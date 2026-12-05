#pragma once
///@file

#include "nix/expr/nixexpr.hh"
#include "nix/expr/symbol-table.hh"

#include <boost/container/static_vector.hpp>

#include <algorithm>
#include <functional>
#include <ranges>

namespace nix {

class EvalMemory;
struct Value;

/**
 * Map one attribute name to its value.
 */
struct Attr
{
    /* the placement of `name` and `pos` in this struct is important.
       both of them are uint32 wrappers, they are next to each other
       to make sure that Attr has no padding on 64 bit machines. that
       way we keep Attr size at two words with no wasted space. */
    Symbol name;
    PosIdx pos;
    Value * value = nullptr;

    Attr(Symbol name, Value * value, PosIdx pos = noPos)
        : name(name)
        , pos(pos)
        , value(value)
    {
    }

    constexpr Attr() {}

    auto operator<=>(const Attr & a) const
    {
        return name <=> a.name;
    }
};

static_assert(
    sizeof(Attr) == 2 * sizeof(uint32_t) + sizeof(Value *),
    "performance of the evaluator is highly sensitive to the size of Attr. "
    "avoid introducing any padding into Attr if at all possible, and do not "
    "introduce new fields that need not be present for almost every instance.");

/**
 * Bindings contains all the attributes of an attribute set. It is defined
 * by its size and its capacity, the capacity being the number of Attr
 * elements allocated after this structure, while the size corresponds to
 * the number of elements already inserted in this structure.
 *
 * Bindings can be efficiently `//`-composed into an intrusive linked list of "layers"
 * that saves on copies and allocations. Each lookup (@see Bindings::get) traverses
 * this linked list until a matching attribute is found (thus overlays earlier in
 * the list take precedence). For iteration over the whole Bindings, an on-the-fly
 * k-way merge is performed by Bindings::iterator class.
 */
class Bindings
{
public:
    using size_type = uint32_t;

    PosIdx pos;

    /**
     * An instance of bindings objects with 0 attributes.
     * This object must never be modified.
     */
    static const constinit Bindings emptyBindings;

private:
    /**
     * Number of attributes in the attrs FAM (Flexible Array Member).
     */
    size_type numAttrs = 0;

    /**
     * Number of attributes with unique names in the layer chain.
     *
     * This is the *real* user-facing size of bindings, whereas @ref numAttrs is
     * an implementation detail of the data structure.
     */
    size_type numAttrsInChain = 0;

    /**
     * Length of the layers list.
     */
    uint32_t numLayers = 1;

    /**
     * Bindings that this attrset is "layered" on top of.
     */
    const Bindings * baseLayer = nullptr;

    /**
     * Flexible array member of attributes.
     */
    Attr attrs[0];

    constexpr Bindings() = default;
    Bindings(const Bindings &) = delete;
    Bindings(Bindings &&) = delete;
    Bindings & operator=(const Bindings &) = delete;
    Bindings & operator=(Bindings &&) = delete;

    ~Bindings() = default;

    friend class BindingsBuilder;

    /**
     * Maximum length of the Bindings layer chains.
     */
    static constexpr unsigned maxLayers = 8;

    /**
     * Cursor over the attributes of one layer that haven't been visited yet.
     */
    struct LayerCursor
    {
        /**
         * Attr that the cursor currently points to.
         */
        const Attr * current;

        /**
         * Number of Attrs from `current` to the end of the layer.
         */
        size_type remaining;

        /**
         * Skip `n` attributes, at most `remaining`.
         */
        void increment(size_type n = 1) noexcept
        {
            current += n;
            remaining -= n;
        }

        bool empty() const noexcept
        {
            return !remaining;
        }
    };

    /**
     * One cursor per non-empty layer, ordered from the topmost layer, whose attributes override those of the layers
     * below it, to the bottom. Users never keep an empty cursor: empty layers are not added, and a cursor is erased as
     * soon as its `remaining` becomes 0, so `current` can always be dereferenced. There are never more than
     * `maxLayers` cursors.
     */
    class BindingsCursor : public boost::container::static_vector<LayerCursor, maxLayers>
    {
    public:
        BindingsCursor() = default;

        /**
         * One cursor at the start of each non-empty layer of `bindings`, or no cursor if `bindings` is null.
         */
        explicit BindingsCursor(const Bindings * bindings) noexcept
        {
            for (auto layer = bindings; layer; layer = layer->baseLayer)
                if (layer->numAttrs != 0)
                    push_back({.current = layer->attrs, .remaining = layer->numAttrs});
        }

        LayerCursor & operator[](size_t n) noexcept
        {
            return data()[n];
        }

        /**
         * Removes the `i`-th layer cursor.
         */
        void erase(size_t i) noexcept
        {
            std::move(data() + i + 1, data() + size(), data() + i);
            pop_back();
        }
    };

    /**
     * Merges the topmost layers of its left operand.
     */
    friend struct ExprOpUpdate;

public:
    size_type size() const
    {
        return numAttrsInChain;
    }

    bool empty() const
    {
        return size() == 0;
    }

    class iterator
    {
    public:
        using value_type = Attr;
        using pointer = const value_type *;
        using reference = const value_type &;
        using difference_type = std::ptrdiff_t;
        using iterator_category = std::forward_iterator_tag;

        friend class Bindings;

    private:
        /**
         * The cursors of the layers, ordered by priority. There are at most `maxLayers` cursors, so a linear scan for
         * the smallest name is cheaper than a priority queue.
         */
        BindingsCursor layers;

        /**
         * The attribute the iterator currently points to.
         */
        pointer current = nullptr;

        /**
         * Whether iterating over a single attribute and not a merge chain.
         */
        bool doMerge = true;

        iterator & finished() noexcept
        {
            current = nullptr;
            return *this;
        }

        /**
         * Point `current` to the smallest name among the layer cursors, or to nullptr if there are no cursors left.
         * For equal names the first cursor wins, because it belongs to the layer with the highest priority.
         */
        void findSmallest() noexcept
        {
            pointer smallest = nullptr;
            for (size_t i = 0; i < layers.size(); ++i)
                if (!smallest || layers[i].current->name < smallest->name)
                    smallest = layers[i].current;
            current = smallest;
        }

        explicit iterator(const Bindings & attrs) noexcept
            : layers(&attrs)
            , doMerge(attrs.baseLayer)
        {
            findSmallest();
        }

    public:
        iterator() = default;

        reference operator*() const noexcept
        {
            return *current;
        }

        pointer operator->() const noexcept
        {
            return current;
        }

        iterator & operator++() noexcept
        {
            if (!doMerge) {
                ++current;
                /* `layers` is not used anywhere else. */
                if (!--layers[0].remaining)
                    return finished();
                return *this;
            }

            /* Advance the layer cursors past the name of `current` and find the next smallest name in the same pass.
               Names are unique within a layer, so each cursor has to skip at most one attribute. */
            Symbol name = current->name;
            pointer smallest = nullptr;
            for (size_t i = 0; i < layers.size();) {
                if (layers[i].current->name == name) {
                    layers[i].increment();
                    if (layers[i].empty()) {
                        layers.erase(i);
                        continue;
                    }
                }
                if (!smallest || layers[i].current->name < smallest->name)
                    smallest = layers[i].current;
                ++i;
            }
            current = smallest;
            return *this;
        }

        iterator operator++(int) noexcept
        {
            iterator tmp = *this;
            ++*this;
            return tmp;
        }

        bool operator==(const iterator & rhs) const noexcept
        {
            return current == rhs.current;
        }
    };

    using const_iterator = iterator;

    void push_back(const Attr & attr)
    {
        attrs[numAttrs++] = attr;
        numAttrsInChain = numAttrs;
    }

    /**
     * Get attribute by name or nullptr if no such attribute exists.
     */
    const Attr * get(Symbol name) const noexcept
    {
        auto getInChunk = [key = Attr{name, nullptr}](const Bindings & chunk) -> const Attr * {
            auto first = chunk.attrs;
            auto last = first + chunk.numAttrs;
            const Attr * i = std::lower_bound(first, last, key);
            if (i != last && i->name == key.name)
                return i;
            return nullptr;
        };

        const Bindings * currentChunk = this;
        while (currentChunk) {
            const Attr * maybeAttr = getInChunk(*currentChunk);
            if (maybeAttr)
                return maybeAttr;
            currentChunk = currentChunk->baseLayer;
        }

        return nullptr;
    }

    /**
     * Check if the layer chain is full.
     */
    bool isLayerListFull() const noexcept
    {
        return numLayers == Bindings::maxLayers;
    }

    /**
     * Test if the length of the linked list of layers is greater than 1.
     */
    bool isLayered() const noexcept
    {
        return numLayers > 1;
    }

    const_iterator begin() const
    {
        return const_iterator(*this);
    }

    const_iterator end() const
    {
        return const_iterator();
    }

    Attr & operator[](size_type pos)
    {
        if (isLayered()) [[unlikely]]
            unreachable();
        return attrs[pos];
    }

    const Attr & operator[](size_type pos) const
    {
        if (isLayered()) [[unlikely]]
            unreachable();
        return attrs[pos];
    }

    void sort();

    /**
     * Get the attributes in lexicographically sorted order. Needed for deterministic
     * iteration order.
     *
     * @note Unlike the overload returning a vector of const Attr *, this
     * copies the attribute values into a @ref out container by value. This is
     * to reduce the amount of indirection. Note that the resulting Attr
     * contents are copies and one must not use a pointer to the Attr object for
     * any purpose other than reading its members.
     *
     * (This create a new *pointer reference to* the same Value, in line with call by need.)
     */
    template<typename C>
    void lexicographicOrder(C & out, const SymbolTable & symbols) const
    {
        out.reserve(size());
        for (auto attr : *this)
            out.push_back(attr);
        assert(out.size() == size());
        std::sort(out.begin(), out.end(), [&symbols](const Attr & a, const Attr & b) {
            std::string_view sa = symbols[a.name], sb = symbols[b.name];
            return sa < sb;
        });
    }

    /**
     * Returns the attributes in lexicographically sorted order.
     */
    std::vector<const Attr *> lexicographicOrder(const SymbolTable & symbols) const
    {
        std::vector<const Attr *> res;
        res.reserve(size());
        std::ranges::transform(*this, std::back_inserter(res), [](const Attr & a) { return &a; });
        std::ranges::sort(res, [&](const Attr * a, const Attr * b) {
            std::string_view sa = symbols[a->name], sb = symbols[b->name];
            return sa < sb;
        });
        return res;
    }

    /**
     * Like Bindings::get, for names that are looked up in increasing order. Each layer keeps a cursor that only moves
     * forward and is advanced by exponential search, so m lookups in a layer of n attributes take
     * O(m + m log(n / m + 1)) comparisons: at most O(m + n), and O(m log n) if m is much smaller than n.
     */
    class ForwardLookup
    {
        BindingsCursor layers;

    public:
        /**
         * Look up names in `bindings`. If `bindings` is null, no name is found.
         */
        explicit ForwardLookup(const Bindings * bindings) noexcept
            : layers(bindings)
        {
        }

        /**
         * Get the attribute named `name`, or nullptr if there is none. `name` must not be less than the name of the
         * previous call.
         */
        const Attr * get(Symbol name) noexcept
        {
            Attr key{name, nullptr};
            auto cursor = layers.data();
            for (auto i = layers.size(); i > 0; --i) {
                /* Find the first attribute from the cursor on that is not less than `name`. */
                size_t bound = 1;
                while (bound <= cursor->remaining && cursor->current[bound - 1].name < name)
                    bound *= 2;
                auto first = cursor->current + bound / 2;
                auto last = cursor->current + std::min<size_t>(bound, cursor->remaining);
                cursor->increment(std::lower_bound(first, last, key) - cursor->current);
                /* All attributes of the layer are less than `name`, and thus less than all names looked up later. */
                if (cursor->empty()) {
                    layers.erase(cursor - layers.data());
                    continue;
                }
                if (cursor->current->name == name)
                    return cursor->current;
                ++cursor;
            }
            return nullptr;
        }
    };

    friend class EvalMemory;
};

static_assert(std::forward_iterator<Bindings::iterator>);
static_assert(std::ranges::forward_range<Bindings>);

/**
 * A wrapper around Bindings that ensures that its always in sorted
 * order at the end. The only way to consume a BindingsBuilder is to
 * call finish(), which sorts the bindings.
 */
class BindingsBuilder final
{
public:
    // needed by std::back_inserter
    using value_type = Attr;
    using size_type = Bindings::size_type;

private:
    Bindings * bindings;
    Bindings::size_type capacity_;

    friend class EvalMemory;

    BindingsBuilder(EvalMemory & mem, SymbolTable & symbols, Bindings * bindings, size_type capacity)
        : bindings(bindings)
        , capacity_(capacity)
        , mem(mem)
        , symbols(symbols)
    {
    }

    /**
     * Finish the newly constructed Bindings as a layer on top of `base`, whose attributes it overrides. The attributes
     * of the new layer must have been inserted in sorted order. `numAttrsInChain` is the number of unique names in the
     * whole chain, which the caller knows from building the layer.
     *
     * This effectively performs an attribute set merge without copying the attributes of `base`, which allows for an
     * efficient implementation of attribute set merges (ExprOpUpdate::eval).
     */
    const Bindings * layerOnTopOf(const Bindings & base, Bindings::size_type numAttrsInChain) noexcept
    {
        assert(numAttrsInChain >= bindings->numAttrs && numAttrsInChain >= base.numAttrsInChain);
        bindings->baseLayer = &base;
        bindings->numLayers = base.numLayers + 1;
        bindings->numAttrsInChain = numAttrsInChain;
        return bindings;
    }

    friend struct ExprOpUpdate;

public:
    std::reference_wrapper<EvalMemory> mem;
    std::reference_wrapper<SymbolTable> symbols;

    void insert(Symbol name, Value * value, PosIdx pos = noPos)
    {
        insert(Attr(name, value, pos));
    }

    void insert(const Attr & attr)
    {
        push_back(attr);
    }

    void push_back(const Attr & attr)
    {
        assert(bindings->numAttrs < capacity_);
        bindings->push_back(attr);
    }

    Value & alloc(Symbol name, PosIdx pos = noPos);

    Value & alloc(std::string_view name, PosIdx pos = noPos);

    const Bindings * finish()
    {
        assert(!bindings->baseLayer);
        bindings->sort();
        return bindings;
    }

    const Bindings * alreadySorted()
    {
        assert(!bindings->baseLayer);
        return bindings;
    }

    size_t capacity() const noexcept
    {
        return capacity_;
    }

    void grow(BindingsBuilder newBindings)
    {
        for (auto & i : *bindings)
            newBindings.push_back(i);
        std::swap(*this, newBindings);
    }

    friend struct ExprAttrs;
};

} // namespace nix
