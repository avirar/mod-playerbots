/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#include "ItemUsageValue.h"
#include "AiFactory.h"
#include "BagPolicy.h"
#include "ChatHelper.h"
#include "ConsumableUsePolicy.h"
#include "CreatureData.h"
#include "DBCStores.h"
#include "DBCStructure.h"
#include "GuildTaskMgr.h"
#include "Item.h"
#include "ItemTemplate.h"
#include "LootObjectStack.h"
#include "ObjectMgr.h"
#include "PlayerbotAI.h"
#include "PlayerbotAIConfig.h"
#include "PlayerbotFactory.h"
#include "Playerbots.h"
#include "ProfessionStockPolicy.h"
#include "ProfessionUsefulPolicy.h"
#include "QuestAction.h"
#include "RandomItemMgr.h"
#include "ServerFacade.h"
#include "SharedDefines.h"
#include "SkeletonKey.h"
#include "SpellCraftCatalog.h"
#include "SpellMgr.h"
#include "StatsWeightCalculator.h"
#include "Trainer.h"
#include "World.h"
#include "WorldConfig.h"

#include <cstdlib>
#include <unordered_map>
#include <unordered_set>

static bool IsRoguePoison(ItemTemplate const* proto);

namespace
{
thread_local uint32 permissiveReagentCheckDepth = 0;

// Nested item usage asks (a material needs a crafted output, which needs another
// material) are evaluated once per top-level item. The cache lives only for the
// duration of that evaluation, so it cannot serve stale inventory or loot data.
thread_local uint32 itemUsageEvaluationDepth = 0;
thread_local std::unordered_map<uint64_t, ItemUsage> itemUsageEvaluationCache;

uint64_t MakeItemUsageKey(uint32 itemId, int32 randomPropertyId)
{
    return (uint64_t(itemId) << 32) | uint64_t(uint32(randomPropertyId));
}

struct ItemUsageEvaluationScope
{
    ItemUsageEvaluationScope() { ++itemUsageEvaluationDepth; }
    ~ItemUsageEvaluationScope() { --itemUsageEvaluationDepth; }
};

constexpr uint32 PROFESSION_MILLING_SPELL = 51005;
constexpr uint32 PROFESSION_PROSPECTING_SPELL = 31252;
constexpr int32 PROFESSION_MATERIAL_SKILL_WINDOW = 50;
constexpr float FOOD_FALLBACK_BETTER_STACKS = 1.0f;

struct ProfessionReagentEntry
{
    uint32 spellId;
    uint32 skillLine;
    uint32 minRank;
};

bool IsProfessionReagentSkill(uint32 skillLine)
{
    switch (skillLine)
    {
        case SKILL_ALCHEMY:
        case SKILL_BLACKSMITHING:
        case SKILL_ENCHANTING:
        case SKILL_ENGINEERING:
        case SKILL_HERBALISM:
        case SKILL_INSCRIPTION:
        case SKILL_JEWELCRAFTING:
        case SKILL_LEATHERWORKING:
        case SKILL_MINING:
        case SKILL_SKINNING:
        case SKILL_TAILORING:
        case SKILL_COOKING:
        case SKILL_FIRST_AID:
        case SKILL_FISHING:
            return true;
        default:
            return false;
    }
}

bool IsProfessionMaterialClass(ItemTemplate const* proto)
{
    if (!proto)
        return false;

    switch (proto->Class)
    {
        case ITEM_CLASS_TRADE_GOODS:
        case ITEM_CLASS_REAGENT:
        case ITEM_CLASS_GEM:
            return true;
        case ITEM_CLASS_MISC:
            return proto->SubClass == ITEM_SUBCLASS_REAGENT;
        default:
            return false;
    }
}

constexpr int32 SPELL_LEARNING_ITEM_1 = 483;
constexpr int32 SPELL_LEARNING_ITEM_2 = 55884;

uint32 GetRecipeItemSpell(ItemTemplate const* proto)
{
    if (!proto || proto->Class != ITEM_CLASS_RECIPE)
        return 0;

    // Plans, formulas and patterns use the special learning layout: Spells[0]
    // is the on-use learner and Spells[1] is the actual recipe spell.
    if (proto->Spells[0].SpellId == SPELL_LEARNING_ITEM_1 || proto->Spells[0].SpellId == SPELL_LEARNING_ITEM_2)
        return proto->Spells[1].SpellId > 0 ? uint32(proto->Spells[1].SpellId) : 0;

    for (uint8 i = 0; i < MAX_ITEM_PROTO_SPELLS; ++i)
    {
        if (proto->Spells[i].SpellId > 0 && proto->Spells[i].SpellTrigger == ITEM_SPELLTRIGGER_LEARN_SPELL_ID)
            return uint32(proto->Spells[i].SpellId);
    }

    return 0;
}

// Trainer-taught recipes carry the real skill requirement in trainer_spell,
// not in the DBC min rank (which is 1 for most profession recipes).
std::unordered_map<uint32, uint32> const& GetTrainerSpellRankIndex()
{
    static std::unordered_map<uint32, uint32> const index = []()
    {
        std::unordered_map<uint32, uint32> result;
        CreatureTemplateContainer const* templates = sObjectMgr->GetCreatureTemplates();
        for (auto const& entry : *templates)
        {
            Trainer::Trainer* trainer = sObjectMgr->GetTrainer(entry.first);
            if (!trainer)
                continue;

            for (Trainer::Spell const& spell : trainer->GetSpells())
            {
                if (!spell.SpellId || !spell.ReqSkillRank)
                    continue;

                auto inserted = result.emplace(spell.SpellId, spell.ReqSkillRank);
                if (!inserted.second && spell.ReqSkillRank < inserted.first->second)
                    inserted.first->second = spell.ReqSkillRank;
            }
        }
        return result;
    }();
    return index;
}

// Plan- and formula-taught recipes carry the real requirement on the item.
std::unordered_map<uint32, uint32> const& GetRecipeItemRankIndex()
{
    static std::unordered_map<uint32, uint32> const index = []()
    {
        std::unordered_map<uint32, uint32> result;
        ItemTemplateContainer const* templates = sObjectMgr->GetItemTemplateStore();
        for (auto const& entry : *templates)
        {
            ItemTemplate const* proto = &entry.second;
            if (proto->Class != ITEM_CLASS_RECIPE || !proto->RequiredSkill || !proto->RequiredSkillRank)
                continue;

            uint32 const spellId = GetRecipeItemSpell(proto);
            if (!spellId)
                continue;

            auto inserted = result.emplace(spellId, proto->RequiredSkillRank);
            if (!inserted.second && proto->RequiredSkillRank < inserted.first->second)
                inserted.first->second = proto->RequiredSkillRank;
        }
        return result;
    }();
    return index;
}

uint32 GetProfessionLearnRank(SkillLineAbilityEntry const* ability)
{
    auto const& trainerRanks = GetTrainerSpellRankIndex();
    auto itr = trainerRanks.find(ability->Spell);
    if (itr != trainerRanks.end())
        return itr->second;

    auto const& recipeRanks = GetRecipeItemRankIndex();
    itr = recipeRanks.find(ability->Spell);
    if (itr != recipeRanks.end())
        return itr->second;

    return ability->MinSkillLineRank;
}

// Reagents of all profession recipes, keyed by item id. Skills are matched at
// use time, so this covers professions the bot does not have without leaking
// them into the bot's item usage.
std::unordered_map<uint32, std::vector<ProfessionReagentEntry>> const& GetProfessionReagentIndex()
{
    static std::unordered_map<uint32, std::vector<ProfessionReagentEntry>> const index = []()
    {
        std::unordered_map<uint32, std::vector<ProfessionReagentEntry>> result;
        for (SkillLineAbilityEntry const* ability : sSkillLineAbilityStore)
        {
            if (!ability || !IsProfessionReagentSkill(ability->SkillLine))
                continue;

            SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(ability->Spell);
            if (!spellInfo)
                continue;

            bool createsItem = false;
            for (uint8 effect = 0; effect < MAX_SPELL_EFFECTS; ++effect)
            {
                uint32 const type = spellInfo->Effects[effect].Effect;
                if (type == SPELL_EFFECT_CREATE_ITEM || type == SPELL_EFFECT_CREATE_ITEM_2 ||
                    type == SPELL_EFFECT_ENCHANT_ITEM || type == SPELL_EFFECT_ENCHANT_ITEM_TEMPORARY ||
                    type == SPELL_EFFECT_ENCHANT_ITEM_PRISMATIC)
                {
                    createsItem = true;
                    break;
                }
            }
            if (!createsItem)
                continue;

            for (uint8 reagent = 0; reagent < MAX_SPELL_REAGENTS; ++reagent)
            {
                uint32 const itemId = spellInfo->Reagent[reagent];
                if (!spellInfo->ReagentCount[reagent] || !itemId)
                    continue;

                result[itemId].push_back({ability->Spell, ability->SkillLine, GetProfessionLearnRank(ability)});
            }
        }
        return result;
    }();
    return index;
}
}  // namespace

uint32 ItemUsageValue::GetRecipeSpell(ItemTemplate const* proto) { return GetRecipeItemSpell(proto); }

ScopedPermissiveReagentCheck::ScopedPermissiveReagentCheck() { ++permissiveReagentCheckDepth; }

ScopedPermissiveReagentCheck::~ScopedPermissiveReagentCheck() { --permissiveReagentCheckDepth; }

ItemUsage ItemUsageValue::Calculate()
{
    ParsedItemUsage const parsed = GetItemIdFromQualifier();
    if (!parsed.itemId)
        return ITEM_USAGE_NONE;

    uint64 const key = MakeItemUsageKey(parsed.itemId, parsed.randomPropertyId);
    if (itemUsageEvaluationDepth == 0)
        itemUsageEvaluationCache.clear();
    else
    {
        auto const cached = itemUsageEvaluationCache.find(key);
        if (cached != itemUsageEvaluationCache.end())
            return cached->second;
    }

    ItemUsage usage;
    {
        ItemUsageEvaluationScope scope;
        usage = CalculateInternal(parsed);
    }

    itemUsageEvaluationCache[key] = usage;
    return usage;
}

ItemUsage ItemUsageValue::CalculateInternal(ParsedItemUsage const& parsed)
{
    uint32 itemId = parsed.itemId;
    uint32 randomPropertyId = parsed.randomPropertyId;
    if (!itemId)
        return ITEM_USAGE_NONE;

    ItemTemplate const* proto = sObjectMgr->GetItemTemplate(itemId);
    if (!proto)
        return ITEM_USAGE_NONE;

    // Flask of the North is reusable, BoP and Alchemy-only. Keep one copy;
    // do not craft or buy more.
    if (proto->ItemId == ConsumableUsePolicy::FLASK_OF_THE_NORTH)
    {
        if (bot->CanUseItem(proto) != EQUIP_ERR_OK)
            return ITEM_USAGE_VENDOR;

        return bot->GetItemCount(proto->ItemId, false) > 0 ? ITEM_USAGE_KEEP : ITEM_USAGE_USE;
    }

    // Recipes have a single decision path: known and duplicate copies are not
    // needed, an owned copy is kept without buying another, and only a missing
    // future/learnable recipe is bought.
    if (proto->Class == ITEM_CLASS_RECIPE)
    {
        // Class, race and required-spell restrictions are not a missing profession rank.
        if (bot->CanUseItem(proto) != EQUIP_ERR_OK)
            return ITEM_USAGE_AH;

        if (proto->RequiredSkill && !bot->HasSkill(proto->RequiredSkill))
            return ITEM_USAGE_AH;

        uint32 const recipeSpell = GetRecipeItemSpell(proto);
        if (recipeSpell && bot->HasSpell(recipeSpell))
            return ITEM_USAGE_AH;

        if (bot->GetItemCount(proto->ItemId, false) > 0)
            return ITEM_USAGE_KEEP;

        if (proto->RequiredSkill && proto->RequiredSkillRank &&
            bot->GetPureSkillValue(proto->RequiredSkill) < proto->RequiredSkillRank)
            return ITEM_USAGE_FUTURE;

        return ITEM_USAGE_SKILL;
    }

    // A tool that is also a weapon can still be a gear upgrade; evaluate that
    // before treating it as a replaceable profession tool.
    if (ProfessionUsefulPolicy::IsToolItem(proto) && proto->Class == ITEM_CLASS_WEAPON)
    {
        ItemUsage const equip = QueryItemUsageForEquip(proto, randomPropertyId);
        if (equip == ITEM_USAGE_EQUIP || equip == ITEM_USAGE_REPLACE)
            return equip;
    }

    // Vendor-bought reagents and crafted vellums are kept at their stock target.
    // Gathered/crafted profession materials are not stack-limited.
    uint32 stockTarget = GetProfessionVendorStockTarget(botAI, proto);
    if (!stockTarget)
        stockTarget = GetProfessionCraftedStockTarget(botAI, proto);

    if (stockTarget)
    {
        uint32 const count = bot->GetItemCount(itemId, false);
        if (count < stockTarget)
            return ITEM_USAGE_SKILL;
        if (count == stockTarget)
            return ITEM_USAGE_KEEP;
    }

    // A missing profession tool is needed before any material/future-reagent
    // classification: transmute stones, rods and kits can also appear in
    // those lists, and the bot must acquire them first.
    if (ProfessionUsefulPolicy::IsMissingToolForBot(botAI, proto))
        return ITEM_USAGE_SKILL;

    if (IsProfessionMaterial(proto))
        return ITEM_USAGE_KEEP;

    if (IsFutureProfessionMaterial(proto))
        return ITEM_USAGE_FUTURE;

    if (IsRealPlayer(botAI->GetMaster()))
    {
        if (IsItemNeededForSkill(proto))
            return ITEM_USAGE_SKILL;

        if ((proto->Class == ITEM_CLASS_TRADE_GOODS || proto->Class == ITEM_CLASS_MISC ||
             proto->Class == ITEM_CLASS_REAGENT) &&
            IsItemNeededForClassSpell(proto))
            return ITEM_USAGE_KEEP;
    }
    else
    {
        bool needItem = false;

        if (IsItemNeededForSkill(proto))
            needItem = true;
        else
        {
            bool lowBagSpace = permissiveReagentCheckDepth == 0 && AI_VALUE(uint8, "bag space") > 50;

            if (proto->Class == ITEM_CLASS_TRADE_GOODS || proto->Class == ITEM_CLASS_MISC ||
                proto->Class == ITEM_CLASS_REAGENT)
                needItem = IsItemNeededForUsefullSpell(proto, lowBagSpace);
        }

        if (needItem)
        {
            float stacks = CurrentStacks(proto);
            if (stacks < 1)
                return ITEM_USAGE_SKILL;  // Buy more.
            if (stacks <= 2)
                return ITEM_USAGE_KEEP;
        }
    }

    if (SkeletonKey::IsKeyItem(proto))
        return ITEM_USAGE_USE;

    const uint32_t maxCount = proto->MaxCount;

    if (proto->Class == ITEM_CLASS_CONSUMABLE &&
        (maxCount == 0 || bot->GetItemCount(itemId, false) < maxCount))
    {
        std::string const foodType = GetConsumableType(proto, PlayerbotAI::IsManaClass(bot));

        if (!foodType.empty() && bot->CanUseItem(proto) == EQUIP_ERR_OK)
        {
            // A better food/drink/potion/bandage already in the bags makes the
            // inferior item not worth crafting. Keep any owned copy as a fallback
            // until a full stack of better food exists; after that it is surplus
            // and can be sold by "s vendor".
            if (HasStrictlyBetterConsumable(proto, foodType))
            {
                if (foodType == "food" && BetterStacks(proto, foodType) >= FOOD_FALLBACK_BETTER_STACKS)
                    return ITEM_USAGE_AH;

                return CurrentStacks(proto) > 0.0f ? ITEM_USAGE_KEEP : ITEM_USAGE_AH;
            }

            bool const buffStock = foodType == "flask" || foodType == "battle elixir" ||
                foodType == "guardian elixir" || foodType == "scroll";
            if (buffStock)
            {
                uint32 const target = foodType == "flask" ? 2 : (foodType == "scroll" ? 5 : 4);
                return bot->GetItemCount(proto->ItemId, false) < target ? ITEM_USAGE_USE : ITEM_USAGE_KEEP;
            }

            float stacks = BetterStacks(proto, foodType);
            if (stacks < 2)
            {
                stacks += CurrentStacks(proto);

                if (stacks < 2)
                    return ITEM_USAGE_USE;  // Buy some to get to 2 stacks
                else if (stacks < 3)        // Keep the item if less than 3 stacks
                    return ITEM_USAGE_KEEP;
            }
        }
    }

    if (bot->GetGuildId() && GuildTaskMgr::instance().IsGuildTaskItem(itemId, bot->GetGuildId()))
        return ITEM_USAGE_GUILD_TASK;

    // Starters the bot can take stay in the bags and are used from there; the core deletes the
    // starting item on accept unless the quest also requires it, so they are never equipped.
    if (IsStartQuestItemUsefulFor(bot, proto))
        return ITEM_USAGE_QUEST;

    ItemUsage equip = QueryItemUsageForEquip(proto, randomPropertyId);
    if (equip != ITEM_USAGE_NONE)
        return equip;

    // Get item instance to check if it's soulbound
    Item* item = bot->GetItemByEntry(proto->ItemId);
    bool isSoulbound = item && item->IsSoulBound();

    if ((proto->Class == ITEM_CLASS_ARMOR || proto->Class == ITEM_CLASS_WEAPON) &&
        botAI->HasSkill(SKILL_ENCHANTING) &&
        proto->Quality >= ITEM_QUALITY_UNCOMMON)
    {
        // Retrieve the bot's Enchanting skill level
        uint32 enchantingSkill = bot->GetSkillValue(SKILL_ENCHANTING);

        // Only disenchant if skilled enough and binding allows it
        if (enchantingSkill >= proto->RequiredDisenchantSkill &&
            (proto->Bonding == BIND_WHEN_PICKED_UP || (proto->Bonding == BIND_WHEN_EQUIPPED && isSoulbound)))
            return ITEM_USAGE_DISENCHANT;
    }

    Player* master = botAI->GetMaster();
    bool botNeedsItemForQuest = IsItemUsefulForQuest(bot, proto);
    bool masterNeedsItemForQuest = master && sPlayerbotAIConfig.SyncQuestWithPlayer && IsItemUsefulForQuest(master, proto);

    // Identify the source of loot
    LootObject lootObject = AI_VALUE(LootObject, "loot target");

    // Get GUID of loot source
    ObjectGuid lootGuid = lootObject.guid;

    // Check if loot source is an item
    bool isLootFromItem = lootGuid.IsItem();

    // If the loot is from an item in the bot’s bags, ignore syncQuestWithPlayer
    if (isLootFromItem && botNeedsItemForQuest)
        return ITEM_USAGE_QUEST;

    // If this is not a SelfBot acting alone and the master needs this quest item, defer to the master
    if (!IsSelfBot(bot) && masterNeedsItemForQuest)
        return ITEM_USAGE_NONE;

    // If the bot itself needs the item for a quest, allow looting
    if (botNeedsItemForQuest)
        return ITEM_USAGE_QUEST;

    // If the bot has the exact quest requirement amount, keep it to prevent a sell/buy cycle
    for (auto const& questPair : botAI->GetCurrentQuestsRequiringItemId(proto->ItemId))
    {
        Quest const* quest = questPair.first;
        if (!quest)
            continue;

        for (uint8 i = 0; i < QUEST_ITEM_OBJECTIVES_COUNT; i++)
        {
            if (quest->RequiredItemId[i] != proto->ItemId)
                continue;

            uint32 currentCount = AI_VALUE2(uint32, "item count", proto->Name1);
            uint32 requiredCount = quest->RequiredItemCount[i];

            if (currentCount == requiredCount)
                return ITEM_USAGE_KEEP;  // Have exact amount needed, keep it
        }
    }

    if (proto->Class == ITEM_CLASS_PROJECTILE && bot->CanUseItem(proto) == EQUIP_ERR_OK)
    {
        ItemUsage ammoUsage = QueryItemUsageForAmmo(proto);
        if (ammoUsage != ITEM_USAGE_NONE)
            return ammoUsage;
    }

    // Keep only the best stone/oil per weapon and the best poison per family; obsolete or
    // mismatched enhancements fall through to VENDOR/AH.
    if (proto->Class == ITEM_CLASS_CONSUMABLE && IsTemporaryWeaponEnchantment(proto) &&
        bot->CanUseItem(proto) == EQUIP_ERR_OK)
    {
        // Rogue poisons only: stones/oils share consumable subclass 8 but use family-less spells,
        // so they take the weapon branch below instead of being sold as obsolete poisons.
        if (IsRoguePoison(proto))
        {
            if (IsBestPoison(proto))
                return ITEM_USAGE_KEEP;
        }
        else
        {
            Item* mainHand = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_MAINHAND);
            Item* offHand = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_OFFHAND);

            bool isBest = false;
            if (mainHand)
            {
                if (Item* stone = botAI->FindStoneFor(mainHand))
                    isBest = stone->GetEntry() == proto->ItemId;
                if (!isBest)
                    if (Item* oil = botAI->FindOilFor(mainHand))
                        isBest = oil->GetEntry() == proto->ItemId;
            }
            if (!isBest && offHand)
            {
                if (Item* stone = botAI->FindStoneFor(offHand))
                    isBest = stone->GetEntry() == proto->ItemId;
                if (!isBest)
                    if (Item* oil = botAI->FindOilFor(offHand))
                        isBest = oil->GetEntry() == proto->ItemId;
            }

            if (isBest)
                return CurrentStacks(proto) < 1 ? ITEM_USAGE_USE : ITEM_USAGE_KEEP;
        }
    }

    // Need to add something like free bagspace or item value.
    if (proto->SellPrice > 0)
    {
        if (proto->Quality >= ITEM_QUALITY_NORMAL && !isSoulbound && proto->Bonding != BIND_WHEN_PICKED_UP)
            return ITEM_USAGE_AH;
        else
            return ITEM_USAGE_VENDOR;
    }

    return ITEM_USAGE_NONE;
}

ItemUsage ItemUsageValue::QueryItemUsageForEquip(ItemTemplate const* itemProto, int32 randomPropertyId)
{
    if (bot->CanUseItem(itemProto) != EQUIP_ERR_OK)
        return ITEM_USAGE_NONE;

    if (itemProto->InventoryType == INVTYPE_NON_EQUIP)
        return ITEM_USAGE_NONE;

    if (itemProto->Class == ITEM_CLASS_QUIVER)
        return QueryItemUsageForQuiver(itemProto);

    Item* pItem = Item::CreateItem(itemProto->ItemId, 1, bot);
    if (!pItem)
        return ITEM_USAGE_NONE;

    uint16 dest;
    InventoryResult result = botAI->CanEquipItem(NULL_SLOT, dest, pItem, true, true);
    pItem->RemoveFromUpdateQueueOf(bot);
    delete pItem;

    if (result != EQUIP_ERR_OK && result != EQUIP_ERR_CANT_CARRY_MORE_OF_THIS)
        return ITEM_USAGE_NONE;

    // Check if unique items are equipped or not
    bool needToCheckUnique = result == EQUIP_ERR_CANT_CARRY_MORE_OF_THIS ||
         itemProto->HasFlag(ITEM_FLAG_UNIQUE_EQUIPPABLE);

    if (needToCheckUnique)
    {
        // Count the total number of the item (equipped + in bags)
        uint32 totalItemCount = bot->GetItemCount(itemProto->ItemId, true);

        // Count the number of the item in bags only
        uint32 bagItemCount = bot->GetItemCount(itemProto->ItemId, false);

        // Determine if the unique item is already equipped
        bool isEquipped = (totalItemCount > bagItemCount);

        if (isEquipped)
            return ITEM_USAGE_NONE;  // Item is already equipped
        // If not equipped, continue processing
    }

    if (itemProto->Class == ITEM_CLASS_CONTAINER)
        return BagPolicy::IsBagUpgradeForBot(bot, itemProto) ? ITEM_USAGE_EQUIP : ITEM_USAGE_NONE;

    if (itemProto->Class == ITEM_CLASS_WEAPON && itemProto->SubClass == ITEM_SUBCLASS_WEAPON_MISC)
        return ITEM_USAGE_NONE;

    bool shouldEquip = false;
    // uint32 statWeight = sRandomItemMgr.GetLiveStatWeight(bot, itemProto->ItemId);
    StatsWeightCalculator calculator(bot);
    calculator.SetItemSetBonus(false);
    calculator.SetOverflowPenalty(false);

    // Apply PvP weights if the bot is specced for PvP
    bool isPvp = sRandomPlayerbotMgr.IsSpecPvp(bot->GetGUID().GetCounter(), bot->getClass());
    if (isPvp)
        calculator.SetPvpSpec(true);

    float itemScore = calculator.CalculateItem(itemProto->ItemId, randomPropertyId);

    if (itemScore)
        shouldEquip = true;

    if (itemProto->Class == ITEM_CLASS_WEAPON && !sRandomItemMgr.CanEquipWeapon(itemProto, bot->getClass()))
        shouldEquip = false;
    if (itemProto->Class == ITEM_CLASS_ARMOR &&
        !sRandomItemMgr.CanEquipArmor(itemProto, bot->getClass(), bot->GetLevel()))
        shouldEquip = false;

    uint8 possibleSlots = 1;
    uint8 dstSlot = botAI->FindEquipSlot(itemProto, NULL_SLOT, true);
    // Check if dest wasn't set correctly by CanEquipItem and use FindEquipSlot instead
    // This occurs with unique items that are already in the bots bags when CanEquipItem is called
    if (dest == 0 && dstSlot != NULL_SLOT)
    {
        // Construct dest from dstSlot
        dest = (INVENTORY_SLOT_BAG_0 << 8) | dstSlot;
    }

    if (dstSlot == EQUIPMENT_SLOT_FINGER1 || dstSlot == EQUIPMENT_SLOT_TRINKET1)
        possibleSlots = 2;

    // Check weapon case separately to keep things a bit cleaner
    bool have2HWeapon = false;
    bool isValidTGWeapon = false;

    if (dstSlot == EQUIPMENT_SLOT_MAINHAND)
    {
        Item* currentWeapon = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_MAINHAND);
        have2HWeapon = currentWeapon && currentWeapon->GetTemplate()->InventoryType == INVTYPE_2HWEAPON;

        // Determine if the new weapon is a valid Titan Grip weapon
        isValidTGWeapon = (itemProto->SubClass == ITEM_SUBCLASS_WEAPON_AXE2 ||
                           itemProto->SubClass == ITEM_SUBCLASS_WEAPON_MACE2 ||
                           itemProto->SubClass == ITEM_SUBCLASS_WEAPON_SWORD2);

        // If the bot can Titan Grip, ignore any 2H weapon that isn't a 2H sword, mace, or axe.
        // If this weapon is 2H but not one of the valid TG weapon types, do not equip it at all.
        if (bot->CanTitanGrip() && itemProto->InventoryType == INVTYPE_2HWEAPON && !isValidTGWeapon)
            return ITEM_USAGE_NONE;

        // Now handle the logic for equipping and possible offhand slots
        // If the bot can Dual Wield and:
        // - The weapon is not 2H and we currently don't have a 2H weapon equipped
        // OR
        // - The bot can Titan Grip and it is a valid TG weapon
        // Then we can consider the offhand slot as well.
        if (bot->CanDualWield() &&
            ((itemProto->InventoryType != INVTYPE_2HWEAPON && !have2HWeapon) ||
             (bot->CanTitanGrip() && isValidTGWeapon)))
        {
            possibleSlots = 2;
        }
    }

    for (uint8 i = 0; i < possibleSlots; i++)
    {
        bool shouldEquipInSlot = shouldEquip;
        Item* oldItem = bot->GetItemByPos(dest + i);

        // No item equipped
        if (!oldItem)
        {
            if (shouldEquipInSlot)
                return ITEM_USAGE_EQUIP;
            else
                return ITEM_USAGE_BAD_EQUIP;
        }

        ItemTemplate const* oldItemProto = oldItem->GetTemplate();
        float oldScore = calculator.CalculateItem(oldItemProto->ItemId, oldItem->GetInt32Value(ITEM_FIELD_RANDOM_PROPERTIES_ID));
        if (oldItem)
        {
            // uint32 oldStatWeight = sRandomItemMgr.GetLiveStatWeight(bot, oldItemProto->ItemId);
            if (itemScore || oldScore)
                shouldEquipInSlot = itemScore > oldScore * sPlayerbotAIConfig.EquipUpgradeThreshold;
        }

        bool existingShouldEquip = true;
        if (oldItemProto->Class == ITEM_CLASS_WEAPON && !sRandomItemMgr.CanEquipWeapon(oldItemProto, bot->getClass()))
            existingShouldEquip = false;

        if (oldItemProto->Class == ITEM_CLASS_ARMOR &&
            !sRandomItemMgr.CanEquipArmor(oldItemProto, bot->getClass(), bot->GetLevel()))
            existingShouldEquip = false;

        // uint32 oldItemPower = sRandomItemMgr.GetLiveStatWeight(bot, oldItemProto->ItemId);
        // uint32 newItemPower = sRandomItemMgr.GetLiveStatWeight(bot, itemProto->ItemId);

        // Compare items based on item level, quality or itemId.
        bool isBetter = false;
        if (itemScore > oldScore)
            isBetter = true;
        // else if (newItemPower == oldScore && itemProto->Quality > oldItemProto->Quality)
        //     isBetter = true;
        // else if (newItemPower == oldScore && itemProto->Quality == oldItemProto->Quality && itemProto->ItemId >
        // oldItemProto->ItemId)
        //     isBetter = true;

        Item* item = CurrentItem(itemProto);
        bool itemIsBroken =
            item && item->GetUInt32Value(ITEM_FIELD_DURABILITY) == 0 && item->GetUInt32Value(ITEM_FIELD_MAXDURABILITY) > 0;
        bool oldItemIsBroken =
            oldItem->GetUInt32Value(ITEM_FIELD_DURABILITY) == 0 && oldItem->GetUInt32Value(ITEM_FIELD_MAXDURABILITY) > 0;

        if (itemProto->ItemId != oldItemProto->ItemId && (shouldEquipInSlot || !existingShouldEquip) && isBetter)
        {
            switch (itemProto->Class)
            {
                case ITEM_CLASS_ARMOR:
                    if (oldItemProto->SubClass <= itemProto->SubClass)
                    {
                        // Need to add some logic to check second slot before returning, but as it happens, all three of these
                        // return vals will result in an attempted equip action so it wouldn't have much effect currently
                        if (itemIsBroken && !oldItemIsBroken)
                            return ITEM_USAGE_BROKEN_EQUIP;
                        else if (shouldEquipInSlot)
                            return ITEM_USAGE_REPLACE;
                        else
                            return ITEM_USAGE_BAD_EQUIP;
                    }
                    // A lower-subclass armor piece is handled by the default case below.
                    [[fallthrough]];
                default:
                {
                    if (itemIsBroken && !oldItemIsBroken)
                        return ITEM_USAGE_BROKEN_EQUIP;
                    else if (shouldEquipInSlot)
                        return ITEM_USAGE_EQUIP;
                    else
                        return ITEM_USAGE_BAD_EQUIP;
                }
            }
        }

        // Item is not better but current item is broken and new one is not.
        if (oldItemIsBroken && !itemIsBroken)
            return ITEM_USAGE_EQUIP;
    }
    return ITEM_USAGE_NONE;
}

ItemUsage ItemUsageValue::QueryItemUsageForAmmo(ItemTemplate const* proto)
{
    if (bot->getClass() != CLASS_HUNTER && bot->getClass() != CLASS_ROGUE && bot->getClass() != CLASS_WARRIOR)
        return ITEM_USAGE_NONE;

    Item* rangedWeapon = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_RANGED);
    uint32 requiredSubClass = 0;

    if (rangedWeapon)
    {
        switch (rangedWeapon->GetTemplate()->SubClass)
        {
            case ITEM_SUBCLASS_WEAPON_GUN:
                requiredSubClass = ITEM_SUBCLASS_BULLET;
                break;
            case ITEM_SUBCLASS_WEAPON_BOW:
            case ITEM_SUBCLASS_WEAPON_CROSSBOW:
                requiredSubClass = ITEM_SUBCLASS_ARROW;
                break;
        }
    }

    // Ensure the item is the correct ammo type for the equipped ranged weapon
    if (proto->SubClass == requiredSubClass)
    {
        float ammoCount = BetterStacks(proto, "ammo");
        float requiredAmmo = (bot->getClass() == CLASS_HUNTER) ? 8 : 2; // Hunters get 8 stacks, others 2
        uint32 currentAmmoId = bot->GetUInt32Value(PLAYER_AMMO_ID);

        // Check if the bot has an ammo type assigned
        if (currentAmmoId == 0)
            return ITEM_USAGE_EQUIP;  // Equip the ammo if no ammo
        // Compare new ammo vs current equipped ammo
        ItemTemplate const* currentAmmoProto = sObjectMgr->GetItemTemplate(currentAmmoId);
        if (currentAmmoProto)
        {
            uint32 currentAmmoDPS = (currentAmmoProto->Damage[0].DamageMin + currentAmmoProto->Damage[0].DamageMax) * 1000 / 2;
            uint32 newAmmoDPS = (proto->Damage[0].DamageMin + proto->Damage[0].DamageMax) * 1000 / 2;

            if (newAmmoDPS > currentAmmoDPS) // New ammo meets upgrade condition
                return ITEM_USAGE_EQUIP;

            if (newAmmoDPS < currentAmmoDPS) // New ammo is worse
                return ITEM_USAGE_NONE;
        }
        // Ensure we have enough ammo in the inventory
        if (ammoCount < requiredAmmo)
        {
            ammoCount += CurrentStacks(proto);

            if (ammoCount < requiredAmmo)  // Buy ammo to reach the proper supply
                return ITEM_USAGE_AMMO;
            else if (ammoCount < requiredAmmo + 1)
                return ITEM_USAGE_KEEP;  // Keep the ammo if we don't have too much.
        }
    }
    return ITEM_USAGE_NONE;
}

ParsedItemUsage ItemUsageValue::GetItemIdFromQualifier()
{
    ParsedItemUsage parsed;

    size_t const pos = qualifier.find(",");
    if (pos != std::string::npos)
    {
        parsed.itemId = atoi(qualifier.substr(0, pos).c_str());
        parsed.randomPropertyId = atoi(qualifier.substr(pos + 1).c_str());
        return parsed;
    }
    else
        parsed.itemId = atoi(qualifier.c_str());
    return parsed;
}

ItemUsage ItemUsageValue::QueryItemUsageForQuiver(ItemTemplate const* proto)
{
    if (bot->getClass() != CLASS_HUNTER)
        return ITEM_USAGE_NONE;

    Item* ranged = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_RANGED);
    if (!ranged)
        return ITEM_USAGE_NONE;

    uint32 neededSubClass;
    switch (ranged->GetTemplate()->SubClass)
    {
        case ITEM_SUBCLASS_WEAPON_BOW:
        case ITEM_SUBCLASS_WEAPON_CROSSBOW:
            neededSubClass = ITEM_SUBCLASS_QUIVER;
            break;
        case ITEM_SUBCLASS_WEAPON_GUN:
            neededSubClass = ITEM_SUBCLASS_AMMO_POUCH;
            break;
        default:
            return ITEM_USAGE_NONE;
    }

    if (proto->SubClass != neededSubClass)
        return ITEM_USAGE_NONE;

    Bag* quiver = GetEquippedQuiver(bot);
    if (!quiver)
    {
        for (uint8 slot = INVENTORY_SLOT_BAG_START; slot < INVENTORY_SLOT_BAG_END; ++slot)
            if (!bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                return ITEM_USAGE_EQUIP;

        return ITEM_USAGE_NONE;
    }

    // The core only swaps if the old contents fit into the new bag
    if (quiver->GetTemplate()->SubClass != neededSubClass)
        return quiver->IsEmpty() ? ITEM_USAGE_EQUIP : ITEM_USAGE_NONE;

    return quiver->GetBagSize() < proto->ContainerSlots ? ITEM_USAGE_EQUIP : ITEM_USAGE_NONE;
}

Bag* ItemUsageValue::GetEquippedQuiver(Player* bot)
{
    for (uint8 slot = INVENTORY_SLOT_BAG_START; slot < INVENTORY_SLOT_BAG_END; ++slot)
        if (Bag* bag = bot->GetBagByPos(slot))
            if (bag->GetTemplate()->Class == ITEM_CLASS_QUIVER)
                return bag;

    return nullptr;
}

bool ItemUsageValue::IsItemUsefulForQuest(Player* player, ItemTemplate const* proto)
{
    PlayerbotAI* botAI = GET_PLAYERBOT_AI(player);
    if (!botAI)
        return false;

    // Core loot gating predicate: also covers quest source items (ItemDrop,
    // e.g. quest keys). The local objective check below is kept because this
    // predicate skips non-raid quests for raid groups.
    if (player->HasQuestForItem(proto->ItemId))
        return true;

    for (uint8 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
    {
        uint32 entry = player->GetQuestSlotQuestId(slot);
        Quest const* quest = sObjectMgr->GetQuestTemplate(entry);
        if (!quest)
            continue;

        // Check if the item itself is needed for the quest
        for (uint8 i = 0; i < 4; i++)
        {
            if (quest->RequiredItemId[i] == proto->ItemId)
            {
                if (player->GetItemCount(proto->ItemId, false) >= quest->RequiredItemCount[i])
                    continue;

                return true; // Item is directly required for a quest
            }
        }

        // Check if the item has spells that create a required quest item
        for (uint8 i = 0; i < MAX_ITEM_SPELLS; i++)
        {
            uint32 spellId = proto->Spells[i].SpellId;
            if (!spellId)
                continue;

            SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
            if (!spellInfo)
                continue;

            for (uint8 effectIndex = 0; effectIndex < MAX_SPELL_EFFECTS; effectIndex++)
            {
                if (spellInfo->Effects[effectIndex].Effect == SPELL_EFFECT_CREATE_ITEM)
                {
                    uint32 createdItemId = spellInfo->Effects[effectIndex].ItemType;

                    // Check if the created item is required for a quest
                    for (uint8 j = 0; j < 4; j++)
                    {
                        if (quest->RequiredItemId[j] == createdItemId)
                        {
                            if (player->GetItemCount(createdItemId, false) >= quest->RequiredItemCount[j])
                                continue;

                            return true; // Item is useful because it creates a required quest item
                        }
                    }
                }
            }
        }
    }

    return false; // Item is not useful for any active quests
}

bool ItemUsageValue::IsStartQuestItemUsefulFor(Player* player, ItemTemplate const* proto)
{
    if (!proto->StartQuest)
        return false;

    Quest const* quest = sObjectMgr->GetQuestTemplate(proto->StartQuest);
    return quest && player->GetQuestStatus(proto->StartQuest) == QUEST_STATUS_NONE &&
        QuestAction::CanAcceptQuest(player, quest);
}

bool ItemUsageValue::IsItemNeededForSkill(ItemTemplate const* proto)
{
    if (ProfessionUsefulPolicy::IsToolItem(proto))
        return ProfessionUsefulPolicy::IsToolNeededByBot(botAI, proto);

    if (ProfessionUsefulPolicy::IsMissingToolForBot(botAI, proto))
        return true;

    return false;
}

bool ItemUsageValue::IsProfessionMaterial(ItemTemplate const* proto)
{
    if (!IsProfessionMaterialClass(proto))
        return false;

    // Vendor stock and crafted supplies have their own two-stack target.
    if (IsProfessionVendorStockCandidate(proto) || GetProfessionCraftedStockTarget(botAI, proto))
        return false;

    if (IsItemNeededForUsefullSpell(proto))
        return true;

    int32 const inscription = int32(bot->GetPureSkillValue(SKILL_INSCRIPTION));
    if (bot->HasSpell(PROFESSION_MILLING_SPELL) && proto->HasFlag(ITEM_FLAG_IS_MILLABLE) &&
        std::abs(int32(proto->RequiredSkillRank) - inscription) <= PROFESSION_MATERIAL_SKILL_WINDOW)
        return true;

    int32 const jewelcrafting = int32(bot->GetPureSkillValue(SKILL_JEWELCRAFTING));
    if (bot->HasSpell(PROFESSION_PROSPECTING_SPELL) && proto->HasFlag(ITEM_FLAG_IS_PROSPECTABLE) &&
        std::abs(int32(proto->RequiredSkillRank) - jewelcrafting) <= PROFESSION_MATERIAL_SKILL_WINDOW)
        return true;

    return false;
}

bool ItemUsageValue::IsFutureProfessionMaterial(ItemTemplate const* proto)
{
    if (!IsProfessionMaterialClass(proto))
        return false;

    // Vendor stock and crafted supplies have their own two-stack target.
    if (IsProfessionVendorStockCandidate(proto) || GetProfessionCraftedStockTarget(botAI, proto))
        return false;

    auto const& index = GetProfessionReagentIndex();
    auto const it = index.find(proto->ItemId);
    if (it != index.end())
    {
        for (ProfessionReagentEntry const& entry : it->second)
        {
            if (!bot->HasSkill(entry.skillLine))
                continue;
            if (bot->HasSpell(entry.spellId))
                continue;  // known recipes go through IsItemNeededForUsefullSpell

            int32 const current = int32(bot->GetPureSkillValue(entry.skillLine));
            if (std::abs(int32(entry.minRank) - current) <= PROFESSION_MATERIAL_SKILL_WINDOW)
                return true;
        }
    }

    // Milling/Prospecting are conversion spells: the input is the target item,
    // not a Reagent[] entry.
    if (!bot->HasSpell(PROFESSION_MILLING_SPELL) && bot->HasSkill(SKILL_INSCRIPTION) &&
        proto->HasFlag(ITEM_FLAG_IS_MILLABLE))
    {
        int32 const current = int32(bot->GetPureSkillValue(SKILL_INSCRIPTION));
        if (std::abs(int32(proto->RequiredSkillRank) - current) <= PROFESSION_MATERIAL_SKILL_WINDOW)
            return true;
    }

    if (!bot->HasSpell(PROFESSION_PROSPECTING_SPELL) && bot->HasSkill(SKILL_JEWELCRAFTING) &&
        proto->HasFlag(ITEM_FLAG_IS_PROSPECTABLE))
    {
        int32 const current = int32(bot->GetPureSkillValue(SKILL_JEWELCRAFTING));
        if (std::abs(int32(proto->RequiredSkillRank) - current) <= PROFESSION_MATERIAL_SKILL_WINDOW)
            return true;
    }

    return false;
}

namespace
{
    // Crafting chains can be cyclic: Remember which items are already being evaluated
    // further up the stack and stop as soon as a cycle closes.
    thread_local std::unordered_set<uint32> itemsBeingEvaluated;

    class UsefullSpellRecursionGuard
    {
    public:
        explicit UsefullSpellRecursionGuard(uint32 itemId)
            : _itemId(itemId), _entered(itemsBeingEvaluated.insert(itemId).second)
        {
        }

        ~UsefullSpellRecursionGuard()
        {
            if (_entered)
                itemsBeingEvaluated.erase(_itemId);
        }

        UsefullSpellRecursionGuard(UsefullSpellRecursionGuard const&) = delete;
        UsefullSpellRecursionGuard& operator=(UsefullSpellRecursionGuard const&) = delete;

        bool Entered() const { return _entered; }

    private:
        uint32 _itemId;
        bool _entered;
    };
}

bool ItemUsageValue::IsItemNeededForUsefullSpell(ItemTemplate const* proto, bool checkAllReagents)
{
    UsefullSpellRecursionGuard guard(proto->ItemId);
    if (!guard.Entered())
        return false;

    for (auto spellId : SpellsUsingItem(proto->ItemId, bot))
    {
        SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
        if (!spellInfo)
            continue;

        if (checkAllReagents && !HasItemsNeededForSpell(spellId, proto))
            continue;

        // Class spells consume reagents without creating items; generic profession spells
        // must not make every trainer recipe's reagent worth hoarding.
        if (spellInfo->SpellFamilyName != SPELLFAMILY_GENERIC)
            return true;

        if (SpellGivesSkillUp(spellId, bot))
            return true;

        // Enchanting scrolls/vellums are treated as marketable by the profession
        // action even at max skill, so their reagents remain useful.
        for (uint8 effect = 0; effect < MAX_SPELL_EFFECTS; ++effect)
        {
            SpellEffectInfo const& effectInfo = spellInfo->Effects[effect];
            if ((effectInfo.Effect == SPELL_EFFECT_ENCHANT_ITEM ||
                 effectInfo.Effect == SPELL_EFFECT_ENCHANT_ITEM_TEMPORARY ||
                 effectInfo.Effect == SPELL_EFFECT_ENCHANT_ITEM_PRISMATIC) &&
                effectInfo.ItemType)
                return true;
        }

        uint32 newItemId = spellInfo->Effects[EFFECT_0].ItemType;
        if (newItemId && newItemId != proto->ItemId)
        {
            ItemUsage usage = AI_VALUE2(ItemUsage, "item usage", newItemId);
            if (usage == ITEM_USAGE_REPLACE || usage == ITEM_USAGE_EQUIP || usage == ITEM_USAGE_AMMO ||
                usage == ITEM_USAGE_QUEST || usage == ITEM_USAGE_SKILL || usage == ITEM_USAGE_USE)
                return true;

            // A material-only output is useful only if something further down the
            // chain consumes it. This avoids keeping an entire smelting chain that
            // ends in a bar nothing uses.
            ItemTemplate const* newProto = sObjectMgr->GetItemTemplate(newItemId);
            if (newProto && (IsItemNeededForUsefullSpell(newProto) || IsFutureProfessionMaterial(newProto)))
                return true;
        }
    }

    return false;
}

bool ItemUsageValue::IsItemNeededForClassSpell(ItemTemplate const* proto)
{
    for (uint32 spellId : SpellsUsingItem(proto->ItemId, bot))
    {
        SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
        if (spellInfo && spellInfo->SpellFamilyName != SPELLFAMILY_GENERIC)
            return true;
    }

    return false;
}

static SpellInfo const* GetTemporaryEnchantSpell(ItemTemplate const* proto)
{
    for (uint8 i = 0; i < MAX_ITEM_PROTO_SPELLS; ++i)
    {
        uint32 spellId = proto->Spells[i].SpellId;
        if (!spellId)
            continue;

        SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
        if (!spellInfo)
            continue;

        for (uint8 j = 0; j < MAX_SPELL_EFFECTS; ++j)
            if (spellInfo->Effects[j].Effect == SPELL_EFFECT_ENCHANT_ITEM_TEMPORARY)
                return spellInfo;
    }

    return nullptr;
}

// True for rogue poisons: their temporary enchant spell is the rogue family and carries a
// per-poison family flag (stones/oils share the subclass but use family-less spells).
static bool IsRoguePoison(ItemTemplate const* proto)
{
    if (proto->SubClass != ITEM_SUBCLASS_CONSUMABLE_OTHER)
        return false;

    SpellInfo const* useSpell = GetTemporaryEnchantSpell(proto);
    return useSpell && useSpell->SpellFamilyName == SPELLFAMILY_ROGUE && !useSpell->SpellFamilyFlags.IsEqual(0, 0, 0);
}

bool ItemUsageValue::IsTemporaryWeaponEnchantment(ItemTemplate const* proto)
{
    return GetTemporaryEnchantSpell(proto) != nullptr;
}

bool ItemUsageValue::IsBestPoison(ItemTemplate const* proto)
{
    // Family comes from the use spell's SpellFamilyFlags (per poison type), not item ids.
    if (!IsRoguePoison(proto))
        return false;

    SpellInfo const* useSpell = GetTemporaryEnchantSpell(proto);

    // Keep only the highest-item-level poison per family (one family per weapon); lower ranks
    // fall through to VENDOR/AH.
    for (Item* item : botAI->GetInventoryItems())
    {
        ItemTemplate const* other = item->GetTemplate();
        if (!other || other->ItemId == proto->ItemId)
            continue;
        if (!IsRoguePoison(other))
            continue;

        // Unusable higher ranks (level or class restriction) must not block a usable lower rank.
        if (bot->CanUseItem(other) != EQUIP_ERR_OK)
            continue;

        SpellInfo const* otherUseSpell = GetTemporaryEnchantSpell(other);
        if (otherUseSpell && otherUseSpell->SpellFamilyFlags == useSpell->SpellFamilyFlags &&
            other->ItemLevel > proto->ItemLevel)
            return false;
    }

    return true;
}

bool ItemUsageValue::HasItemsNeededForSpell(uint32 spellId, ItemTemplate const* proto)
{
    SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
    if (!spellInfo)
        return false;

    for (uint8 i = 0; i < MAX_SPELL_REAGENTS; i++)
    {
        // Same validity check Spell::CheckItems uses: invalid/sentinel reagent ids are skipped.
        if (spellInfo->Reagent[i] <= 0)
            continue;

        if (proto && proto->ItemId == uint32(spellInfo->Reagent[i]) &&
            spellInfo->ReagentCount[i] == 1)  // If we only need 1 item then current item does not need to be
                                              // checked since we are looting/buying or already have it.
            continue;

        ItemTemplate const* reqProto = sObjectMgr->GetItemTemplate(spellInfo->Reagent[i]);
        if (!reqProto)
            continue;

        uint32 count = AI_VALUE2(uint32, "item count", reqProto->Name1);

        if (count < spellInfo->ReagentCount[i])
            return false;
    }

    return true;
}

Item* ItemUsageValue::CurrentItem(ItemTemplate const* proto)
{
    Item* bestItem = nullptr;
    std::vector<Item*> found = AI_VALUE2(std::vector<Item*>, "inventory items", chat->FormatItem(proto));
    for (auto item : found)
    {
        if (bestItem && item->GetUInt32Value(ITEM_FIELD_DURABILITY) < bestItem->GetUInt32Value(ITEM_FIELD_DURABILITY))
            continue;

        if (bestItem && item->GetCount() < bestItem->GetCount())
            continue;

        bestItem = item;
    }

    return bestItem;
}

float ItemUsageValue::CurrentStacks(ItemTemplate const* proto)
{
    uint32 maxStack = proto->GetMaxStackSize();

    std::vector<Item*> found = AI_VALUE2(std::vector<Item*>, "inventory items", chat->FormatItem(proto));

    float itemCount = 0;

    for (auto stack : found)
    {
        itemCount += stack->GetCount();
    }

    return itemCount / maxStack;
}

float ItemUsageValue::BetterStacks(ItemTemplate const* proto, std::string const itemType)
{
    std::vector<Item*> items = AI_VALUE2(std::vector<Item*>, "inventory items", itemType);

    float stacks = 0;

    for (auto& otherItem : items)
    {
        ItemTemplate const* otherProto = otherItem->GetTemplate();

        if (otherProto->Class != proto->Class || otherProto->SubClass != proto->SubClass)
            continue;

        if (otherProto->ItemId == proto->ItemId)
            continue;

        bool atLeastAsGood;
        if (itemType == "food")
            atLeastAsGood = ConsumableUsePolicy::IsAtLeastAsGoodFood(bot, otherProto, proto);
        else if (itemType == "drink")
            atLeastAsGood = ConsumableUsePolicy::IsAtLeastAsGoodDrink(bot, otherProto, proto);
        else
            atLeastAsGood = otherProto->ItemLevel >= proto->ItemLevel;
        if (!atLeastAsGood)
            continue;

        stacks += CurrentStacks(otherProto);
    }

    return stacks;
}

bool ItemUsageValue::HasStrictlyBetterConsumable(ItemTemplate const* proto, std::string const itemType)
{
    std::vector<Item*> items = AI_VALUE2(std::vector<Item*>, "inventory items", itemType);

    for (auto& otherItem : items)
    {
        ItemTemplate const* otherProto = otherItem->GetTemplate();

        if (otherProto->Class != proto->Class || otherProto->SubClass != proto->SubClass)
            continue;

        if (otherProto->ItemId == proto->ItemId)
            continue;

        if (bot->CanUseItem(otherProto) != EQUIP_ERR_OK)
            continue;

        bool strictlyBetter = false;
        if (itemType == "food")
            strictlyBetter = ConsumableUsePolicy::IsStrictlyBetterFood(bot, otherProto, proto);
        else if (itemType == "drink")
            strictlyBetter = ConsumableUsePolicy::IsStrictlyBetterDrink(bot, otherProto, proto);
        else if (itemType == "flask" || itemType == "battle elixir" || itemType == "guardian elixir" ||
                 itemType == "scroll")
        {
            if (itemType == "scroll" &&
                ConsumableUsePolicy::ScrollCategory(otherProto) != ConsumableUsePolicy::ScrollCategory(proto))
                continue;

            strictlyBetter = ConsumableUsePolicy::IsStrictlyBetterBuffItem(bot, otherProto, proto);
        }
        else
            strictlyBetter = otherProto->ItemLevel > proto->ItemLevel;

        if (strictlyBetter)
            return true;
    }

    return false;
}

std::vector<uint32> ItemUsageValue::SpellsUsingItem(uint32 itemId, Player* bot)
{
    std::vector<uint32> retSpells;

    if (!bot || !itemId)
        return retSpells;

    // The item-to-spell relation is immutable; the catalog filters out generic
    // profession spells that do not create or enchant anything, matching the
    // old spellbook walk. Keep the old active-rank check (not HasActiveSpell)
    // so off-spec reagents are treated exactly as before.
    PlayerSpellMap const& spellMap = bot->GetSpellMap();
    for (uint32 spellId : SpellCraftCatalog::Instance().SpellsUsingItem(itemId))
    {
        auto const spell = spellMap.find(spellId);
        if (spell == spellMap.end() || spell->second->State == PLAYERSPELL_REMOVED || !spell->second->Active)
            continue;

        SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
        if (!spellInfo)
            continue;

        // Skip only spells the server itself will not charge reagents for (Glyph of Renewed Life);
        // SPELL_ATTR_PASSIVE alone does not mean the reagent is unused.
        if (bot->CanNoReagentCast(spellInfo))
            continue;

        retSpells.push_back(spellId);
    }

    return retSpells;
}

int32 ItemUsageValue::CraftSkillGainChance(uint32 skillValue, uint32 grayLevel, uint32 yellowLevel)
{
    // Keep this in sync with Player::UpdateCraftSkill / CraftSkillGainChance in
    // PlayerUpdates.cpp. Crafting interpolates between the orange and grey chances;
    // SkillChance.Yellow/Green only apply to gathering and scripted gains.
    int32 const orangeChance = sWorld->getIntConfig(CONFIG_SKILL_CHANCE_ORANGE) * 10;
    int32 const grayChance = sWorld->getIntConfig(CONFIG_SKILL_CHANCE_GREY) * 10;

    if (grayLevel <= yellowLevel)
        return skillValue < grayLevel ? orangeChance : grayChance;

    if (skillValue <= yellowLevel)
        return orangeChance;
    if (skillValue >= grayLevel)
        return grayChance;

    return grayChance + int32(int64(grayLevel - skillValue) * (orangeChance - grayChance) /
                              (grayLevel - yellowLevel));
}

int32 ItemUsageValue::CraftSkillGainChance(uint32 spellId, Player* bot)
{
    if (!bot)
        return 0;

    int32 best = 0;
    SkillLineAbilityMapBounds bounds = sSpellMgr->GetSkillLineAbilityMapBounds(spellId);
    for (SkillLineAbilityMap::const_iterator itr = bounds.first; itr != bounds.second; ++itr)
    {
        SkillLineAbilityEntry const* skill = itr->second;
        if (!skill->SkillLine)
            continue;

        uint32 const skillValue = bot->GetPureSkillValue(skill->SkillLine);
        best = std::max(best, CraftSkillGainChance(skillValue, skill->TrivialSkillLineRankHigh,
                                                   skill->TrivialSkillLineRankLow));
    }
    return best;
}

bool ItemUsageValue::SpellGivesSkillUp(uint32 spellId, Player* bot)
{
    return CraftSkillGainChance(spellId, bot) > 0;
}

std::string const ItemUsageValue::GetConsumableType(ItemTemplate const* proto, bool hasMana)
{
    std::string const foodType = "";

    if (proto->SubClass == ITEM_SUBCLASS_FLASK)
        return "flask";
    if (proto->SubClass == ITEM_SUBCLASS_ELIXIR)
    {
        if (ConsumableUsePolicy::IsGuardianElixir(proto))
            return "guardian elixir";
        if (ConsumableUsePolicy::IsBattleElixir(proto))
            return "battle elixir";
        return "";
    }
    if (ConsumableUsePolicy::IsScroll(proto))
        return "scroll";

    if ((proto->SubClass == ITEM_SUBCLASS_CONSUMABLE || proto->SubClass == ITEM_SUBCLASS_FOOD))
    {
        if (proto->Spells[0].SpellCategory == 11)
            return "food";
        else if (proto->Spells[0].SpellCategory == 59 && hasMana)
            return "drink";
    }

    if (proto->SubClass == ITEM_SUBCLASS_POTION || proto->SubClass == ITEM_SUBCLASS_FLASK)
    {
        for (int j = 0; j < MAX_ITEM_PROTO_SPELLS; j++)
        {
            SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(proto->Spells[j].SpellId);
            if (spellInfo)
                for (int i = 0; i < 3; i++)
                {
                    if (spellInfo->Effects[i].Effect == SPELL_EFFECT_ENERGIZE && hasMana)
                        return "mana potion";

                    if (spellInfo->Effects[i].Effect == SPELL_EFFECT_HEAL)
                        return "healing potion";
                }
        }
    }

    if (proto->SubClass == ITEM_SUBCLASS_BANDAGE)
    {
        return "bandage";
    }

    return "";
}

ItemUsage ItemUpgradeValue::Calculate()
{
    ParsedItemUsage parsed = GetItemIdFromQualifier();
    uint32 itemId = parsed.itemId;
    uint32 randomPropertyId = parsed.randomPropertyId;
    if (!itemId)
        return ITEM_USAGE_NONE;

    ItemTemplate const* proto = sObjectMgr->GetItemTemplate(itemId);
    if (!proto)
        return ITEM_USAGE_NONE;

    ItemUsage equip = QueryItemUsageForEquip(proto, randomPropertyId);
    if (equip != ITEM_USAGE_NONE)
        return equip;

    if (proto->Class == ITEM_CLASS_PROJECTILE && bot->CanUseItem(proto) == EQUIP_ERR_OK)
        return QueryItemUsageForAmmo(proto);

    return ITEM_USAGE_NONE;
}
