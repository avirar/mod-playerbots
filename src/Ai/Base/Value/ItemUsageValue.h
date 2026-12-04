/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#ifndef PLAYERBOTS_ITEMUSAGEVALUE_H
#define PLAYERBOTS_ITEMUSAGEVALUE_H

#include "NamedObjectContext.h"
#include "Value.h"

class Bag;
class Item;
class Player;
class PlayerbotAI;

struct ItemTemplate;

// While alive, reagent usefulness is computed without the high-bag-space
// "all other reagents present" filter, including for crafted outputs.
class ScopedPermissiveReagentCheck
{
public:
    ScopedPermissiveReagentCheck();
    ~ScopedPermissiveReagentCheck();
    ScopedPermissiveReagentCheck(ScopedPermissiveReagentCheck const&) = delete;
    ScopedPermissiveReagentCheck& operator=(ScopedPermissiveReagentCheck const&) = delete;
};
struct ParsedItemUsage
{
    uint32 itemId = 0;
    int32 randomPropertyId = 0;
};
enum ItemUsage : uint32
{
    ITEM_USAGE_NONE = 0,
    ITEM_USAGE_EQUIP = 1,
    ITEM_USAGE_REPLACE = 2,
    ITEM_USAGE_BAD_EQUIP = 3,
    ITEM_USAGE_BROKEN_EQUIP = 4,
    ITEM_USAGE_QUEST = 5,
    ITEM_USAGE_SKILL = 6,
    ITEM_USAGE_USE = 7,
    ITEM_USAGE_GUILD_TASK = 8,
    ITEM_USAGE_DISENCHANT = 9,
    ITEM_USAGE_AH = 10,
    ITEM_USAGE_KEEP = 11,
    ITEM_USAGE_VENDOR = 12,
    ITEM_USAGE_AMMO = 13,
    ITEM_USAGE_FUTURE = 14
};

class ItemUsageValue : public CalculatedValue<ItemUsage>, public Qualified
{
public:
    ItemUsageValue(PlayerbotAI* botAI, std::string const name = "item usage") : CalculatedValue<ItemUsage>(botAI, name)
    {
    }

    ItemUsage Calculate() override;

protected:
    ItemUsage QueryItemUsageForEquip(ItemTemplate const* proto, int32 randomPropertyId = 0);
    ItemUsage QueryItemUsageForAmmo(ItemTemplate const* proto);
    ItemUsage QueryItemUsageForQuiver(ItemTemplate const* proto);
    ParsedItemUsage GetItemIdFromQualifier();

private:
    ItemUsage CalculateInternal(ParsedItemUsage const& parsed);
    bool IsItemUsefulForQuest(Player* player, ItemTemplate const* proto);
    bool IsStartQuestItemUsefulFor(Player* player, ItemTemplate const* proto);
    bool IsItemNeededForSkill(ItemTemplate const* proto);
    bool IsFutureProfessionMaterial(ItemTemplate const* proto);
    bool HasItemsNeededForSpell(uint32 spellId, ItemTemplate const* proto);
    Item* CurrentItem(ItemTemplate const* proto);
    float CurrentStacks(ItemTemplate const* proto);
    float BetterStacks(ItemTemplate const* proto, std::string const usageType = "");
    bool HasStrictlyBetterConsumable(ItemTemplate const* proto, std::string const usageType);

public:
    bool IsItemNeededForUsefullSpell(ItemTemplate const* proto, bool checkAllReagents = false);
    /** True when a class spell (non-generic family) consumes the item as a reagent. */
    bool IsItemNeededForClassSpell(ItemTemplate const* proto);
    /** True for gathered or crafted profession materials that should not be limited by stack count. */
    bool IsProfessionMaterial(ItemTemplate const* proto);
    /** True if this poison is the highest item level of its family (use-spell SpellFamilyFlags). */
    bool IsBestPoison(ItemTemplate const* proto);
    /** True for temporary weapon enhancements (stones, oils, poisons). */
    bool IsTemporaryWeaponEnchantment(ItemTemplate const* proto);

    static Bag* GetEquippedQuiver(Player* bot);
    static std::vector<uint32> SpellsUsingItem(uint32 itemId, Player* bot);
    static bool SpellGivesSkillUp(uint32 spellId, Player* bot);
    // The spell taught by a recipe item (Spells[1], learn-spell trigger).
    static uint32 GetRecipeSpell(ItemTemplate const* proto);
    // Exact core crafting chance (PlayerUpdates.cpp): orange at TrivialSkillLineRankLow,
    // grey at TrivialSkillLineRankHigh, linearly interpolated in between. The value is in
    // the same tenths-of-percent units as UpdateSkillPro.
    static int32 CraftSkillGainChance(uint32 skillValue, uint32 grayLevel, uint32 yellowLevel);
    static int32 CraftSkillGainChance(uint32 spellId, Player* bot);

    static std::string const GetConsumableType(ItemTemplate const* proto, bool hasMana);
};

class ItemUpgradeValue : public ItemUsageValue
{
public:
    ItemUpgradeValue(PlayerbotAI* botAI, std::string const name = "item upgrade") : ItemUsageValue(botAI, name) {}

    ItemUsage Calculate() override;
};

#endif
