#include "dlc_actions.h"

#include "inventory.h"

#include "../core/version_detect.h"

namespace trinity::game::dlc
{
    namespace
    {
        // A revision we have an inventory add path for. Inventory::AddItem is
        // built on the create-recipe + commit-placement signatures, which are
        // pinned per TU; an unknown TU means the signatures may not resolve, so
        // the action is not offered rather than attempted and half-applied.
        bool RevisionSupported()
        {
            const auto& v = core::GetGameVersion();
            return v.isSupported && v.tu != core::GameTU::Unknown;
        }

        // Second chance at a type id: walk the already-built catalog and match
        // the authored engine key. Deliberately gated on CatalogReady() so a
        // probe never triggers the (expensive) catalog build - probing must not
        // mutate anything, and building the catalog is a visible side effect.
        bool FindTypeIdInCatalog(const char* key, uint16_t& out)
        {
            if (!Inventory::CatalogReady()) return false;
            const int categories = Inventory::CatalogCategoryCount();
            for (int c = 0; c < categories; ++c)
            {
                const int count = Inventory::CatalogItemCount(c);
                for (int i = 0; i < count; ++i)
                {
                    Inventory::ItemInfo info{};
                    if (!Inventory::GetCatalogItem(c, i, &info)) continue;
                    if (!info.key || std::strcmp(info.key, key) != 0) continue;
                    out = info.typeId;
                    return true;
                }
            }
            return false;
        }
    }

    ItemAction ProbeItem(const Record& r, bool checkOwned)
    {
        ItemAction action;
        action.defaultCount = 1;

        const bool supported = RevisionSupported();
        const bool ready = supported && Inventory::Ready();

        // The authored key is the only thing that can be looked up. The archive
        // key (r.key) is a table-local ordinal and is never fed to the item
        // table - that is the whole point of the split.
        const bool resolvable = !r.name.empty();

        uint16_t typeId = 0;
        bool found = false;
        if (supported && ready && resolvable)
        {
            const auto live = Inventory::ProbeLiveItemByKey(r.name.c_str(), checkOwned);
            action.registered  = live.registered;
            action.cached      = live.cached;
            action.canLazyLoad = live.canLazyLoad;
            action.liveKey     = live.actualKey;
            action.owned       = live.owned;
            action.typeId      = live.registered ? live.typeId : 0;
            if (live.registered && live.typeId && (live.cached || live.canLazyLoad))
            {
                typeId = live.typeId;
                found = true;
            }
            if (!found)
            {
                found = FindTypeIdInCatalog(r.name.c_str(), typeId);
                if (found)
                {
                    action.registered = true;
                    action.cached = true;
                    if (checkOwned) action.owned = Inventory::IsTypeIdOwned(typeId);
                }
            }
        }

        action.gate = ClassifyGate(supported, ready, resolvable, found);
        if (found) action.typeId = typeId;
        return action;
    }

    bool ResolveLiveItemName(uint16_t typeId, char* out, size_t n)
    {
        if (!typeId || !out || !n) return false;
        out[0] = '\0';
        return Inventory::NameForTypeId(typeId, out, n) && out[0] != '\0';
    }

    bool GrantItem(const Record& r, int64_t count)
    {
        const ItemAction action = ProbeItem(r, false);
        if (action.gate != Gate::Ready) return false;
        if (count < 1) return false;
        return Inventory::AddItem(action.typeId, count);
    }
}
