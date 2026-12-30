#include "nix/util/mounted-source-accessor.hh"
#include "nix/util/users.hh"
#include "nix/expr/eval-cache.hh"
#include "nix/store/sqlite.hh"
#include "nix/expr/eval.hh"
#include "nix/expr/eval-inline.hh"
#include "nix/store/store-api.hh"
#include "nix/store/globals.hh"
// Need specialization involving `SymbolStr` just in this one module.
#include "nix/util/strings-inline.hh"

namespace nix::eval_cache {

void CachedEvalError::anchor() {}

CachedEvalError::CachedEvalError(ref<AttrCursor> cursor, Symbol attr)
    : CloneableError(cursor->root->state, "cached failure of attribute '%s'", cursor->getAttrPathStr(attr))
    , cursor(cursor)
    , attr(attr)
{
}

void CachedEvalError::force()
{
    auto & v = cursor->forceValue();

    if (v.type() == nAttrs) {
        auto a = v.attrs()->get(this->attr);

        state.forceValue(*a->value, a->pos);
    }

    // Shouldn't happen.
    throw EvalError(
        state, "evaluation of cached failed attribute '%s' unexpectedly succeeded", cursor->getAttrPathStr(attr));
}

static const char * schema = R"sql(
create table if not exists Attributes (
    parent      integer not null,
    name        text,
    type        integer not null,
    value       text,
    context     text,
    primary key (parent, name)
);
)sql";

struct AttrDb
{
    std::atomic_bool failed{false};

    const StoreDirConfig & cfg;

    struct State
    {
        SQLite db;
        SQLiteStmt insertAttribute;
        SQLiteStmt insertAttributeWithContext;
        SQLiteStmt queryAttribute;
        SQLiteStmt queryAttributes;
        SQLiteStmt upsertAttribute;
        SQLiteStmt insertAttributeIfNotExists;
        SQLiteStmt deleteMissingChildren;
    };

    std::unique_ptr<Sync<State>> _state;

    SymbolTable & symbols;

    AttrDb(const StoreDirConfig & cfg, const Hash & fingerprint, SymbolTable & symbols)
        : cfg(cfg)
        , _state(std::make_unique<Sync<State>>())
        , symbols(symbols)
    {
        auto state(_state->lock());

        auto cacheDir = getCacheDir() / "eval-cache-v6";
        createDirs(cacheDir);

        auto dbPath = cacheDir / (fingerprint.to_string(HashFormat::Base16, false) + ".sqlite");

        state->db = SQLite(dbPath, {.useWAL = settings.useSQLiteWAL});
        state->db.isCache();
        state->db.exec(schema);

        state->insertAttribute.create(
            state->db, "insert or replace into Attributes(parent, name, type, value) values (?, ?, ?, ?)");

        state->insertAttributeWithContext.create(
            state->db, "insert or replace into Attributes(parent, name, type, value, context) values (?, ?, ?, ?, ?)");

        state->queryAttribute.create(
            state->db, "select rowid, type, value, context from Attributes where parent = ? and name = ?");

        /* Explicitly order by 'name' to facilitate fast lookups for callers. SQLite's binary
           collation matches the sorting order used by 'SortedSymbols::Compare'. This sort is
           practically free as it leverages the primary key index. We specify it explicitly
           because SQL does not guarantee result order without an 'ORDER BY' clause. */
        state->queryAttributes.create(state->db, "select name from Attributes where parent = ? order by name");

        state->upsertAttribute.create(
            state->db,
            "insert into Attributes(parent, name, type, value) values (?, ?, ?, ?) "
            "on conflict(parent, name) do update set type = excluded.type, value = excluded.value "
            "returning rowid");

        state->insertAttributeIfNotExists.create(
            state->db, "insert or ignore into Attributes(parent, name, type, value) values (?, ?, ?, ?)");

        state->deleteMissingChildren.create(state->db, "delete from Attributes where parent = ? and type = 3");
    }

    /* Each write is a transaction of its own, taken with the write lock up
       front. Evaluators of the same flake share the cache file and a
       transaction kept open across their reads pins a snapshot: in WAL mode
       a write from a stale snapshot fails at once, without the busy handler
       and this cache then gave up for the rest of the process. An immediate
       transaction instead waits for the other writer. */
    template<typename F>
    AttrId doSQLite(const F & fun)
    {
        if (failed)
            return 0;
        try {
            auto state(_state->lock());
            state->db.exec("begin immediate;");
            try {
                auto rowId = fun(*state);
                state->db.exec("commit;");
                return rowId;
            } catch (...) {
                try {
                    state->db.exec("rollback;");
                } catch (...) {
                    ignoreExceptionExceptInterrupt();
                }
                throw;
            }
        } catch (SQLiteError &) {
            ignoreExceptionExceptInterrupt();
            failed = true;
            return 0;
        }
    }

    AttrId setAttrs(AttrKey key, const SortedSymbols & attrs)
    {
        return doSQLite([&](State & state) {
            // Seal the attribute names: we now know the complete set.
            auto upsertAttribute(state.upsertAttribute.use()
                                     .apply(key.first)
                                     .apply(symbols[key.second])
                                     .apply(AttrType::FullAttrs)
                                     .apply(0, false));
            upsertAttribute.next();
            auto rowId = (AttrId) upsertAttribute.getInt(0);
            assert(rowId);
            state.deleteMissingChildren.use().apply(rowId).exec();

            // Insert children as placeholders, but don't replace existing entries
            for (auto & attr : attrs)
                state.insertAttributeIfNotExists.use()
                    .apply(rowId)
                    .apply(symbols[attr])
                    .apply(AttrType::Placeholder)
                    .apply(0, false)
                    .exec();

            return rowId;
        });
    }

    AttrId setString(AttrKey key, std::string_view s, const Value::StringWithContext::Context * context = nullptr)
    {
        return doSQLite([&](State & state) {
            if (context) {
                std::string ctx;
                bool first = true;
                for (auto * elem : *context) {
                    if (!first)
                        ctx.push_back(' ');
                    ctx.append(elem->view());
                    first = false;
                }
                state.insertAttributeWithContext.use()
                    .apply(key.first)
                    .apply(symbols[key.second])
                    .apply(AttrType::String)
                    .apply(s)
                    .apply(ctx)
                    .exec();
            } else {
                state.insertAttribute.use()
                    .apply(key.first)
                    .apply(symbols[key.second])
                    .apply(AttrType::String)
                    .apply(s)
                    .exec();
            }

            return state.db.getLastInsertedRowId();
        });
    }

    AttrId setBool(AttrKey key, bool b)
    {
        return doSQLite([&](State & state) {
            state.insertAttribute.use()
                .apply(key.first)
                .apply(symbols[key.second])
                .apply(AttrType::Bool)
                .apply(b ? 1 : 0)
                .exec();

            return state.db.getLastInsertedRowId();
        });
    }

    AttrId setInt(AttrKey key, int n)
    {
        return doSQLite([&](State & state) {
            state.insertAttribute.use()
                .apply(key.first)
                .apply(symbols[key.second])
                .apply(AttrType::Int)
                .apply(n)
                .exec();

            return state.db.getLastInsertedRowId();
        });
    }

    AttrId setListOfStrings(AttrKey key, const std::vector<std::string> & l)
    {
        return doSQLite([&](State & state) {
            state.insertAttribute.use()
                .apply(key.first)
                .apply(symbols[key.second])
                .apply(AttrType::ListOfStrings)
                .apply(dropEmptyInitThenConcatStringsSep("\t", l))
                .exec();

            return state.db.getLastInsertedRowId();
        });
    }

    AttrId setPlaceholder(AttrKey key)
    {
        return doSQLite([&](State & state) {
            /* Another evaluator may have inserted the row and cached members
               beneath it since this cursor looked it up. Those members hang off
               the row id, so the row is kept rather than replaced. */
            state.insertAttributeIfNotExists.use()
                .apply(key.first)
                .apply(symbols[key.second])
                .apply(AttrType::Placeholder)
                .apply(0, false)
                .exec();

            auto queryAttribute(state.queryAttribute.use().apply(key.first).apply(symbols[key.second]));
            if (!queryAttribute.next())
                throw Error("placeholder for '%s' vanished from the evaluation cache", symbols[key.second]);
            return (AttrId) queryAttribute.getInt(0);
        });
    }

    AttrId setMissing(AttrKey key)
    {
        return doSQLite([&](State & state) {
            state.insertAttribute.use()
                .apply(key.first)
                .apply(symbols[key.second])
                .apply(AttrType::Missing)
                .apply(0, false)
                .exec();

            return state.db.getLastInsertedRowId();
        });
    }

    AttrId setMisc(AttrKey key)
    {
        return doSQLite([&](State & state) {
            state.insertAttribute.use()
                .apply(key.first)
                .apply(symbols[key.second])
                .apply(AttrType::Misc)
                .apply(0, false)
                .exec();

            return state.db.getLastInsertedRowId();
        });
    }

    AttrId setFailed(AttrKey key)
    {
        return doSQLite([&](State & state) {
            state.insertAttribute.use()
                .apply(key.first)
                .apply(symbols[key.second])
                .apply(AttrType::Failed)
                .apply(0, false)
                .exec();

            return state.db.getLastInsertedRowId();
        });
    }

    std::optional<std::pair<AttrId, AttrValue>> getAttr(AttrKey key)
    {
        auto state(_state->lock());

        auto queryAttribute(state->queryAttribute.use().apply(key.first).apply(symbols[key.second]));
        if (!queryAttribute.next())
            return {};

        auto rowId = (AttrId) queryAttribute.getInt(0);
        auto type = (AttrType) queryAttribute.getInt(1);

        switch (type) {
        case AttrType::Placeholder:
            return {{rowId, placeholder_t()}};
        case AttrType::FullAttrs: {
            // FIXME: expensive, should separate this out.
            // Rows arrive ordered by `name`.
            std::vector<Symbol> attrs;
            auto queryAttributes(state->queryAttributes.use().apply(rowId));
            while (queryAttributes.next())
                attrs.emplace_back(symbols.create(queryAttributes.getStr(0)));
            return {{rowId, SortedSymbols{std::move(attrs)}}};
        }
        case AttrType::String: {
            NixStringContext context;
            if (!queryAttribute.isNull(3))
                for (auto & s : tokenizeString<std::vector<std::string>>(queryAttribute.getStr(3), " "))
                    context.insert(NixStringContextElem::parse(s));
            return {{rowId, string_t{queryAttribute.getStr(2), context}}};
        }
        case AttrType::Bool:
            return {{rowId, queryAttribute.getInt(2) != 0}};
        case AttrType::Int:
            return {{rowId, int_t{NixInt{queryAttribute.getInt(2)}}}};
        case AttrType::ListOfStrings:
            return {{rowId, tokenizeString<std::vector<std::string>>(queryAttribute.getStr(2), "\t")}};
        case AttrType::Missing:
            return {{rowId, missing_t()}};
        case AttrType::Misc:
            return {{rowId, misc_t()}};
        case AttrType::Failed:
            return {{rowId, failed_t()}};
        default:
            throw Error("unexpected type in evaluation cache");
        }
    }
};

static std::shared_ptr<AttrDb> makeAttrDb(const StoreDirConfig & cfg, const Hash & fingerprint, SymbolTable & symbols)
{
    try {
        return std::make_shared<AttrDb>(cfg, fingerprint, symbols);
    } catch (SQLiteError &) {
        ignoreExceptionExceptInterrupt();
        return nullptr;
    }
}

EvalCache::EvalCache(
    std::optional<std::reference_wrapper<const Hash>> useCache, EvalState & state, RootLoader rootLoader)
    : db(useCache ? makeAttrDb(*state.store, *useCache, state.symbols) : nullptr)
    , state(state)
    , rootLoader(rootLoader)
{
}

Value * EvalCache::getRootValue()
{
    if (!value) {
        debug("getting root value");
        value = allocRootValue(rootLoader());
    }
    return *value;
}

ref<AttrCursor> EvalCache::getRoot()
{
    return make_ref<AttrCursor>(ref(shared_from_this()), std::nullopt);
}

AttrCursor::AttrCursor(
    ref<EvalCache> root, Parent parent, Value * value, std::optional<std::pair<AttrId, AttrValue>> && cachedValue)
    : root(root)
    , parent(parent)
    , cachedValue(std::move(cachedValue))
{
    if (value)
        _value = allocRootValue(value);
}

AttrKey AttrCursor::getKey()
{
    if (!parent)
        return {0, root->state.s.epsilon};
    if (!parent->first->cachedValue) {
        parent->first->cachedValue = root->db->getAttr(parent->first->getKey());
        assert(parent->first->cachedValue);
    }
    return {parent->first->cachedValue->first, parent->second};
}

Value & AttrCursor::getValue()
{
    if (!_value) {
        if (parent) {
            auto & vParent = parent->first->getValue();
            root->state.forceAttrs(vParent, noPos, "while searching for an attribute");
            auto attr = vParent.attrs()->get(parent->second);
            if (!attr)
                throw Error("attribute '%s' is unexpectedly missing", getAttrPathStr());
            _value = allocRootValue(attr->value);
        } else
            _value = allocRootValue(root->getRootValue());
    }
    return **_value;
}

void AttrCursor::fetchCachedValue()
{
    if (!cachedValue)
        cachedValue = root->db->getAttr(getKey());
    if (cachedValue && std::get_if<failed_t>(&cachedValue->second) && parent)
        throw CachedEvalError(parent->first, parent->second);
}

AttrPath AttrCursor::getAttrPath() const
{
    if (parent) {
        auto attrPath = parent->first->getAttrPath();
        attrPath.push_back(parent->second);
        return attrPath;
    } else
        return {};
}

AttrPath AttrCursor::getAttrPath(Symbol name) const
{
    auto attrPath = getAttrPath();
    attrPath.push_back(name);
    return attrPath;
}

std::string AttrCursor::getAttrPathStr() const
{
    return getAttrPath().to_string(root->state);
}

std::string AttrCursor::getAttrPathStr(Symbol name) const
{
    return getAttrPath(name).to_string(root->state);
}

Value & AttrCursor::forceValue()
{
    debug("evaluating uncached attribute '%s'", getAttrPathStr());

    auto & v = getValue();

    try {
        root->state.forceValue(v, noPos);
    } catch (InvalidPathError &) {
        /* The evaluation cache does not store `InvalidPathError`. The validity of store paths can trigger this error.
           The flake is irrelevant. */
        throw;
    } catch (EvalError &) {
        debug("setting '%s' to failed", getAttrPathStr());
        if (root->db)
            cachedValue = {root->db->setFailed(getKey()), failed_t()};
        throw;
    }

    if (root->db && (!cachedValue || std::get_if<placeholder_t>(&cachedValue->second))) {
        if (v.type() == nString) {
            NixStringContext context;
            copyContext(v, context);
            cachedValue = {
                root->db->setString(getKey(), v.string_view(), v.context()),
                string_t{v.string_view(), std::move(context)}};
        } else if (v.type() == nPath) {
            auto path = v.path().path;
            cachedValue = {root->db->setString(getKey(), path.abs()), string_t{path.abs(), {}}};
        } else if (v.type() == nBool)
            cachedValue = {root->db->setBool(getKey(), v.boolean()), v.boolean()};
        else if (v.type() == nInt)
            cachedValue = {root->db->setInt(getKey(), v.integer().value), int_t{v.integer()}};
        else if (v.type() == nAttrs)
            ; // FIXME: do something?
        else
            cachedValue = {root->db->setMisc(getKey()), misc_t()};
    }

    return v;
}

Suggestions AttrCursor::getSuggestionsForAttr(Symbol name)
{
    auto attrNames = getAttrs();
    StringSet strAttrNames;
    for (auto & name : attrNames)
        strAttrNames.insert(std::string(root->state.symbols[name]));

    return Suggestions::bestMatches(strAttrNames, root->state.symbols[name]);
}

std::shared_ptr<AttrCursor> AttrCursor::maybeGetAttr(Symbol name)
{
    if (root->db) {
        fetchCachedValue();

        if (cachedValue) {
            if (auto attrs = std::get_if<SortedSymbols>(&cachedValue->second)) {
                auto it =
                    std::lower_bound(attrs->begin(), attrs->end(), name, SortedSymbols::Compare{root->state.symbols});
                if (it != attrs->end() && *it == name) {
                    return std::make_shared<AttrCursor>(root, std::make_pair(ref(shared_from_this()), name));
                }
                return nullptr;
            } else if (std::get_if<placeholder_t>(&cachedValue->second)) {
                auto attr = root->db->getAttr({cachedValue->first, name});
                if (attr) {
                    if (std::get_if<missing_t>(&attr->second))
                        return nullptr;
                    else if (std::get_if<failed_t>(&attr->second))
                        throw CachedEvalError(ref(shared_from_this()), name);
                    else
                        return std::make_shared<AttrCursor>(
                            root, std::make_pair(ref(shared_from_this()), name), nullptr, std::move(attr));
                }
                // Incomplete attrset, so need to fall thru and
                // evaluate to see whether 'name' exists
            } else
                return nullptr;
            // error<TypeError>("'%s' is not an attribute set", getAttrPathStr()).debugThrow();
        }
    }

    auto & v = forceValue();

    if (v.type() != nAttrs)
        return nullptr;
    // error<TypeError>("'%s' is not an attribute set", getAttrPathStr()).debugThrow();

    auto attr = v.attrs()->get(name);

    if (!attr) {
        if (root->db) {
            if (!cachedValue)
                cachedValue = {root->db->setPlaceholder(getKey()), placeholder_t()};
            root->db->setMissing({cachedValue->first, name});
        }
        return nullptr;
    }

    std::optional<std::pair<AttrId, AttrValue>> cachedValue2;
    if (root->db) {
        if (!cachedValue)
            cachedValue = {root->db->setPlaceholder(getKey()), placeholder_t()};
        cachedValue2 = {root->db->setPlaceholder({cachedValue->first, name}), placeholder_t()};
    }

    return make_ref<AttrCursor>(
        root, std::make_pair(ref(shared_from_this()), name), attr->value, std::move(cachedValue2));
}

std::shared_ptr<AttrCursor> AttrCursor::maybeGetAttr(std::string_view name)
{
    return maybeGetAttr(root->state.symbols.create(name));
}

ref<AttrCursor> AttrCursor::getAttr(Symbol name)
{
    auto p = maybeGetAttr(name);
    if (!p)
        throw Error("attribute '%s' does not exist", getAttrPathStr(name));
    return ref(p);
}

ref<AttrCursor> AttrCursor::getAttr(std::string_view name)
{
    return getAttr(root->state.symbols.create(name));
}

OrSuggestions<ref<AttrCursor>> AttrCursor::findAlongAttrPath(const AttrPath & attrPath)
{
    auto res = shared_from_this();
    for (auto & attr : attrPath) {
        auto child = res->maybeGetAttr(attr);
        if (!child) {
            auto suggestions = res->getSuggestionsForAttr(attr);
            return OrSuggestions<ref<AttrCursor>>::failed(suggestions);
        }
        res = child;
    }
    return ref(res);
}

std::string AttrCursor::getString()
{
    if (root->db) {
        fetchCachedValue();
        if (cachedValue && !std::get_if<placeholder_t>(&cachedValue->second)) {
            if (auto s = std::get_if<string_t>(&cachedValue->second)) {
                debug("using cached string attribute '%s'", getAttrPathStr());
                return s->first;
            } else
                root->state.error<TypeError>("'%s' is not a string", getAttrPathStr()).debugThrow();
        }
    }

    const Value & v = forceValue();
    const ValueType type = v.type();

    if (type == nString)
        return std::string(v.string_view());

    if (type == nPath) {
        const SourcePath sourcePath = v.path();
        /* See the comment in libexpr/value-to-xml.cc about separate roots. */
        return sourcePath.accessor == root->state.rootFS ? sourcePath.path.abs() : sourcePath.to_string();
    }

    root->state.error<TypeError>("'%s' is not a string but %s", getAttrPathStr(), showType(v)).debugThrow();
}

string_t AttrCursor::getStringWithContext()
{
    if (root->db) {
        fetchCachedValue();
        if (cachedValue && !std::get_if<placeholder_t>(&cachedValue->second)) {
            if (auto s = std::get_if<string_t>(&cachedValue->second)) {
                StorePathSet paths;
                for (auto & c : s->second) {
                    const StorePath & path = std::visit(
                        overloaded{
                            [&](const NixStringContextElem::DrvDeep & d) -> const StorePath & { return d.drvPath; },
                            [&](const NixStringContextElem::Built & b) -> const StorePath & {
                                return b.drvPath->getBaseStorePath();
                            },
                            [&](const NixStringContextElem::Opaque & o) -> const StorePath & { return o.path; },
                        },
                        c.raw);
                    root->state.store->addTempRoot(path);
                    paths.insert(path);
                }
                if (paths.empty() || root->state.store->queryValidPaths(paths).size() == paths.size()) {
                    debug("using cached string attribute '%s'", getAttrPathStr());
                    return *s;
                }
            } else
                root->state.error<TypeError>("'%s' is not a string", getAttrPathStr()).debugThrow();
        }
    }

    const Value & v = forceValue();
    const ValueType type = v.type();

    if (type == nString) {
        NixStringContext context;
        copyContext(v, context);
        return {std::string{v.string_view()}, std::move(context)};
    }

    if (type == nPath) {
        const SourcePath sourcePath = v.path();
        const EvalState & state = root->state;

        if (sourcePath.accessor == state.rootFS) {
            if (!state.store->isInStore(sourcePath.path.abs()))
                return {sourcePath.path.abs(), NixStringContext{}};

            /* Admittedly, a bit of a hack. Since flakes used to be eagerly copied to the store, the caller could
               rely on the fact that anything from flake trees was already in the store and didn't need to care about
               context.
               At the time of writing this hack, InstallableValue::toApp is the only caller and it uses
               string context to figure out what "lazy" paths to fetch to the store. Paths by themselves don't have
               context, but we can guess by looking up the "mount". */
            auto [sp, _] = state.store->toStorePath(sourcePath.path.abs());
            NixStringContext context;
            if (state.storeFS->getMount(CanonPath(state.store->printStorePath(sp))))
                context.insert(NixStringContextElem::Opaque{std::move(sp)});
            return {sourcePath.path.abs(), context};
        }

        /* Only corepkgsFS paths will end up here for now. */
        return {sourcePath.to_string(), {}};
    }

    root->state.error<TypeError>("'%s' is not a string but %s", getAttrPathStr(), showType(v)).debugThrow();
}

bool AttrCursor::getBool()
{
    if (root->db) {
        fetchCachedValue();
        if (cachedValue && !std::get_if<placeholder_t>(&cachedValue->second)) {
            if (auto b = std::get_if<bool>(&cachedValue->second)) {
                debug("using cached Boolean attribute '%s'", getAttrPathStr());
                return *b;
            } else
                root->state.error<TypeError>("'%s' is not a Boolean", getAttrPathStr()).debugThrow();
        }
    }

    auto & v = forceValue();

    if (v.type() != nBool)
        root->state.error<TypeError>("'%s' is not a Boolean", getAttrPathStr()).debugThrow();

    return v.boolean();
}

NixInt AttrCursor::getInt()
{
    if (root->db) {
        fetchCachedValue();
        if (cachedValue && !std::get_if<placeholder_t>(&cachedValue->second)) {
            if (auto i = std::get_if<int_t>(&cachedValue->second)) {
                debug("using cached integer attribute '%s'", getAttrPathStr());
                return i->x;
            } else
                root->state.error<TypeError>("'%s' is not an integer", getAttrPathStr()).debugThrow();
        }
    }

    auto & v = forceValue();

    if (v.type() != nInt)
        root->state.error<TypeError>("'%s' is not an integer", getAttrPathStr()).debugThrow();

    return v.integer();
}

std::vector<std::string> AttrCursor::getListOfStrings()
{
    if (root->db) {
        fetchCachedValue();
        if (cachedValue && !std::get_if<placeholder_t>(&cachedValue->second)) {
            if (auto l = std::get_if<std::vector<std::string>>(&cachedValue->second)) {
                debug("using cached list of strings attribute '%s'", getAttrPathStr());
                return *l;
            } else
                root->state.error<TypeError>("'%s' is not a list of strings", getAttrPathStr()).debugThrow();
        }
    }

    debug("evaluating uncached attribute '%s'", getAttrPathStr());

    auto & v = getValue();
    root->state.forceValue(v, noPos);

    if (v.type() != nList)
        root->state.error<TypeError>("'%s' is not a list", getAttrPathStr()).debugThrow();

    std::vector<std::string> res;

    for (auto elem : v.listView())
        res.push_back(
            std::string(root->state.forceStringNoCtx(*elem, noPos, "while evaluating an attribute for caching")));

    if (root->db)
        cachedValue = {root->db->setListOfStrings(getKey(), res), res};

    return res;
}

SortedSymbols AttrCursor::getAttrs()
{
    if (root->db) {
        fetchCachedValue();
        if (cachedValue && !std::get_if<placeholder_t>(&cachedValue->second)) {
            if (auto attrs = std::get_if<SortedSymbols>(&cachedValue->second)) {
                debug("using cached attrset attribute '%s'", getAttrPathStr());
                return *attrs;
            } else
                root->state.error<TypeError>("'%s' is not an attribute set", getAttrPathStr()).debugThrow();
        }
    }

    auto & v = forceValue();

    if (v.type() != nAttrs)
        root->state.error<TypeError>("'%s' is not an attribute set", getAttrPathStr()).debugThrow();

    std::vector<Symbol> raw;
    for (auto & attr : *getValue().attrs())
        raw.push_back(attr.name);
    std::sort(raw.begin(), raw.end(), SortedSymbols::Compare{root->state.symbols});
    SortedSymbols attrs{std::move(raw)};

    if (root->db)
        cachedValue = {root->db->setAttrs(getKey(), attrs), attrs};

    return attrs;
}

bool AttrCursor::isDerivation()
{
    auto aType = maybeGetAttr(root->state.s.type);
    return aType && aType->getString() == "derivation";
}

StorePath AttrCursor::forceDerivation()
{
    auto aDrvPath = getAttr(root->state.s.drvPath);
    auto drvPath = root->state.store->parseStorePath(aDrvPath->getString());
    drvPath.requireDerivation();
    if (!settings.readOnlyMode) {
        root->state.store->addTempRoot(drvPath);
        if (!root->state.store->isValidPath(drvPath)) {
            /* The eval cache contains 'drvPath', but the actual path has
               been garbage-collected. So force it to be regenerated. */
            aDrvPath->forceValue();
            if (!root->state.store->isValidPath(drvPath))
                throw Error(
                    "don't know how to recreate store derivation '%s'!", root->state.store->printStorePath(drvPath));
        }
    }
    return drvPath;
}

} // namespace nix::eval_cache
