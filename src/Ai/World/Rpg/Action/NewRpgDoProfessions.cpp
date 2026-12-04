/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#include "NewRpgDoProfessions.h"
#include "NewRpgHelpers.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Bag.h"
#include "BudgetValues.h"
#include "ChatHelper.h"
#include "Creature.h"
#include "DBCStores.h"
#include "DBCStructure.h"
#include "GameObject.h"
#include "Item.h"
#include "ItemKeepPolicy.h"
#include "ItemTemplate.h"
#include "ItemUsageValue.h"
#include "Log.h"
#include "ProfessionUsefulPolicy.h"
#include "LootValues.h"
#include "ObjectAccessor.h"
#include "ObjectDefines.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "PlayerbotTextMgr.h"
#include "Playerbots.h"
#include "SharedDefines.h"
#include "SpellCraftCatalog.h"
#include "SpellFocusMgr.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "StatsWeightCalculator.h"
#include "Trainer.h"
#include "WorldSession.h"

namespace
{
struct ProfessionRecipe
{
    uint32 spellId = 0;
    uint32 outputItemId = 0;
    uint32 outputCount = 1;
    uint32 skillLine = 0;
    int32 chance = 0;
    uint32 tier = 0;
    uint32 reagentItems = 0;
    float efficiency = 0.0f;
    uint8 usefulRank = 255;
    ItemUsage usage = ITEM_USAGE_NONE;
    uint32 spellFocus = 0;
    bool useful = false;
    bool noItemSpell = false;  // enchanting: target a bag item instead of creating one
    bool marketable = false;   // enchanting: the scroll output is auction-worthy
    bool hasCooldown = false;
    std::array<uint32, MAX_SPELL_REAGENTS> reagents{};
    std::array<uint8, MAX_SPELL_REAGENTS> reagentCounts{};
};

struct ConversionCandidate
{
    uint32 spellId = 0;
    uint32 inputItemId = 0;
    uint32 inputCount = 0;
    std::unordered_map<uint32, LootTemplateOutput> outputs;
};

struct VendorOffer
{
    ObjectGuid guid{};
    uint32 price{0};  // discounted unit price
    uint32 buyCount{1};
    uint32 stock{0};  // units left; UINT32_MAX when unlimited
};

struct BagSnapshot
{
    std::unordered_map<uint32, uint32> counts;
    std::unordered_map<uint32, std::vector<uint32>> stacks;
    std::unordered_map<uint32, std::vector<VendorOffer>> vendorItems;
    std::vector<ConversionCandidate> conversions;
};

struct CraftPlan
{
    std::unordered_map<uint32, uint32> available;
    std::unordered_map<uint32, uint32> required;
    std::unordered_map<uint32, std::vector<uint32>> stacks;
    std::unordered_set<uint32> seeded;
    std::unordered_set<uint32> visiting;
    std::unordered_set<uint32> plannedSpells;
    uint32 moneyBudget{0};
    std::vector<NewRpgInfo::DoProfessions::CraftStep> steps;
};

struct CraftPlanContext
{
    Player* bot = nullptr;
    NewRpgInfo const* info = nullptr;
    std::vector<ProfessionRecipe> const* recipes = nullptr;
    std::unordered_map<uint32, std::vector<size_t>> const* craftIndex = nullptr;
    BagSnapshot const* bags = nullptr;
    CraftPlan plan;
};

constexpr uint32 BASIC_CAMPFIRE_SPELL = 818;
constexpr uint32 COOKING_FIRE_FOCUS = 4;
constexpr uint32 CAMPFIRE_WAIT_MS = 10 * IN_MILLISECONDS;

constexpr uint32 CONVERSION_LOOT_TIMEOUT_MS = 15 * IN_MILLISECONDS;
constexpr uint32 CONVERSION_LOOT_HARD_TIMEOUT_MS = 30 * IN_MILLISECONDS;
constexpr uint32 CONVERSION_GRACE_MS = 6 * IN_MILLISECONDS;
constexpr uint32 CONVERSION_FAILURE_MEMORY_MS = 30 * IN_MILLISECONDS;
constexpr uint32 VENDOR_FAILURE_MEMORY_MS = 5 * MINUTE * IN_MILLISECONDS;
constexpr uint32 RECIPE_FAILURE_MEMORY_MS = 30 * IN_MILLISECONDS;
// A session that cannot cast at all must not retry every recipe forever.
constexpr uint8 MAX_PROFESSION_CAST_FAILURES = 20;
// A bag-full vendor sell that has not freed space within this window ends the session.
constexpr uint32 BAG_FULL_SELL_RETRY_MS = 10 * IN_MILLISECONDS;
constexpr uint8 MAX_CRAFT_DEPTH = 5;
constexpr size_t MAX_PLAN_STEPS = 20;
// Spread loot groups (1/6 gems, 25% pigments) stay plannable; 1-3% chase
// outputs do not consume the whole plan budget.
constexpr float MIN_CONVERSION_EXPECTED = 0.1f;

uint32 GetProfessionSkillLine(uint32 spellId)
{
    SkillLineAbilityMapBounds const bounds = sSpellMgr->GetSkillLineAbilityMapBounds(spellId);
    for (auto itr = bounds.first; itr != bounds.second; ++itr)
    {
        SkillLineAbilityEntry const* ability = itr->second;
        if (ability && IsProfessionSkill(ability->SkillLine))
            return ability->SkillLine;
    }
    return 0;
}

struct PlanTreeNode
{
    uint32 itemId = 0;
    uint32 casts = 0;
    uint32 outputCount = 1;  // guaranteed items per cast, used for dependency accounting
    float expectedYield = 1.0f;
    bool variableYield = false;
    uint32 spellId = 0;
    uint32 skillLine = 0;
    bool buy = false;
    std::vector<PlanTreeNode> children;
};

void MergePlanNode(std::vector<PlanTreeNode>& level, PlanTreeNode const& node)
{
    for (PlanTreeNode& existing : level)
    {
        if (existing.itemId != node.itemId || existing.spellId != node.spellId || existing.buy != node.buy)
            continue;

        existing.casts += node.casts;
        existing.variableYield = existing.variableYield || node.variableYield;
        for (PlanTreeNode const& child : node.children)
            MergePlanNode(existing.children, child);
        return;
    }

    level.push_back(node);
}

// Rebuilds the dependency tree from the flat, post-order pendingCrafts list: every step
// appears after the steps that produced its reagents, so produced items can be matched
// to the next consumer that needs them.
class PlanTreeBuilder
{
public:
    explicit PlanTreeBuilder(std::vector<NewRpgInfo::DoProfessions::CraftStep> const& steps) : _steps(steps) {}

    PlanTreeNode Build(ProfessionRecipe const& recipe)
    {
        for (NewRpgInfo::DoProfessions::CraftStep const& step : _steps)
            AddStep(step);

        PlanTreeNode root;
        root.spellId = recipe.spellId;
        root.itemId = recipe.outputItemId;
        root.casts = 1;
        root.outputCount = std::max<uint32>(1, recipe.outputCount);
        root.expectedYield = float(root.outputCount);
        root.skillLine = recipe.skillLine ? recipe.skillLine : GetProfessionSkillLine(recipe.spellId);

        for (uint8 i = 0; i < MAX_SPELL_REAGENTS; ++i)
            if (recipe.reagentCounts[i])
                Consume(recipe.reagents[i], recipe.reagentCounts[i], root.children);

        return root;
    }

private:
    void AddStep(NewRpgInfo::DoProfessions::CraftStep const& step)
    {
        SpellCraftInfo const* craft = step.spellId ? SpellCraftCatalog::Instance().Get(step.spellId) : nullptr;

        PlanTreeNode node;
        node.spellId = step.spellId;
        node.skillLine = step.skillLine ? step.skillLine : GetProfessionSkillLine(step.spellId);
        node.buy = step.spellId == 0;

        if (node.buy)
        {
            node.itemId = step.expectedItemId;
            node.casts = std::max<uint32>(1, step.inputCount);
        }
        else
        {
            node.itemId = step.expectedItemId;
            if (!node.itemId && craft)
                node.itemId = craft->outputItemId;
            node.casts = 1;
            node.outputCount = craft && craft->outputCount ? craft->outputCount : 1;
            node.expectedYield = float(node.outputCount);

            if (step.inputItemId)
            {
                node.expectedYield = step.expectedYield > 0.0f ? step.expectedYield : 1.0f;
                node.variableYield = step.variableYield;
                // Dependency accounting stays integral; the display shows the float yield.
                node.outputCount = std::max<uint32>(1, uint32(node.expectedYield));
                Consume(step.inputItemId, std::max<uint32>(1, step.inputCount), node.children);
            }
            else if (craft)
            {
                for (uint8 i = 0; i < MAX_SPELL_REAGENTS; ++i)
                    if (craft->reagentCounts[i])
                        Consume(craft->reagents[i], craft->reagentCounts[i], node.children);
            }
        }

        size_t const index = _nodes.size();
        _nodes.push_back(std::move(node));
        _remaining.push_back(_nodes.back().casts * _nodes.back().outputCount);
        _attached.push_back(false);

        if (_nodes.back().itemId)
            _supplies[_nodes.back().itemId].push_back(index);
    }

    void Consume(uint32 itemId, uint32 count, std::vector<PlanTreeNode>& children)
    {
        auto const supply = _supplies.find(itemId);
        if (supply == _supplies.end() || !count)
            return;

        std::vector<size_t> used;
        auto& stack = supply->second;
        while (count > 0 && !stack.empty())
        {
            size_t const index = stack.back();
            if (!_remaining[index])
            {
                stack.pop_back();
                continue;
            }

            uint32 const taken = std::min(count, _remaining[index]);
            _remaining[index] -= taken;
            count -= taken;
            used.push_back(index);

            if (!_remaining[index])
                stack.pop_back();
        }

        // The stack is consumed newest first; attach in chronological order.
        for (auto it = used.rbegin(); it != used.rend(); ++it)
        {
            if (_attached[*it])
                continue;

            _attached[*it] = true;
            MergePlanNode(children, _nodes[*it]);
        }
    }

    std::vector<NewRpgInfo::DoProfessions::CraftStep> const& _steps;
    std::vector<PlanTreeNode> _nodes;
    std::vector<uint32> _remaining;
    std::vector<bool> _attached;
    std::unordered_map<uint32, std::vector<size_t>> _supplies;
};

std::string FormatYield(float yield)
{
    uint32 const tenths = uint32(std::round(yield * 10.0f));
    if (tenths % 10 == 0)
        return std::to_string(tenths / 10);

    return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10);
}

std::string FormatPlanNode(PlanTreeNode const& node)
{
    std::string text;
    if (node.spellId)
    {
        if (SpellInfo const* spell = sSpellMgr->GetSpellInfo(node.spellId))
            text = ChatHelper::FormatRecipeLink(spell, node.skillLine);
        else
            text = std::to_string(node.spellId);
    }
    else if (ItemTemplate const* proto = sObjectMgr->GetItemTemplate(node.itemId))
        text = ChatHelper::FormatItem(proto);
    else
        text = std::to_string(node.itemId);

    if (node.casts > 1)
    {
        text += (node.variableYield ? " ~x" : " x");
        text += std::to_string(node.casts);
    }

    if (node.variableYield || std::fabs(node.expectedYield - 1.0f) > 0.001f)
    {
        std::string itemLink;
        if (ItemTemplate const* proto = sObjectMgr->GetItemTemplate(node.itemId))
            itemLink = ChatHelper::FormatItem(proto);
        else
            itemLink = std::to_string(node.itemId);

        text += " (";
        if (node.variableYield)
            text += '~';
        text += "x" + FormatYield(node.expectedYield) + " " + itemLink + ")";
    }

    if (node.buy)
        text += " (Buy)";

    return text;
}

void AppendPlanTree(std::vector<std::string>& lines, PlanTreeNode const& node, uint32 level)
{
    for (PlanTreeNode const& child : node.children)
    {
        lines.push_back(std::string(level, '>') + ' ' + FormatPlanNode(child));
        AppendPlanTree(lines, child, level + 1);
    }
}

std::string GetCraftReason(ProfessionRecipe const& recipe)
{
    if (!recipe.useful)
        return PlayerbotTextMgr::instance().GetBotTextOrDefault("rpg_professions_reason_skillup", "skill up", {});

    char const* key = "rpg_professions_reason_useful";
    char const* fallback = "needed item";
    switch (recipe.usage)
    {
        case ITEM_USAGE_EQUIP:
        case ITEM_USAGE_REPLACE:
        case ITEM_USAGE_BAD_EQUIP:
        case ITEM_USAGE_BROKEN_EQUIP:
            key = "rpg_professions_reason_equip";
            fallback = "equip";
            break;
        case ITEM_USAGE_USE:
            key = "rpg_professions_reason_use";
            fallback = "consumable";
            break;
        case ITEM_USAGE_QUEST:
            key = "rpg_professions_reason_quest";
            fallback = "quest item";
            break;
        case ITEM_USAGE_GUILD_TASK:
            key = "rpg_professions_reason_guild_task";
            fallback = "guild task";
            break;
        case ITEM_USAGE_AMMO:
            key = "rpg_professions_reason_ammo";
            fallback = "ammo";
            break;
        case ITEM_USAGE_KEEP:
            key = "rpg_professions_reason_weapon_enchant";
            fallback = "weapon enchant";
            break;
        default:
            break;
    }

    return PlayerbotTextMgr::instance().GetBotTextOrDefault(key, fallback, {});
}

void AnnounceProfessionPlan(PlayerbotAI* botAI, ProfessionRecipe const& recipe,
                            NewRpgInfo::DoProfessions const& data)
{
    PlanTreeBuilder builder(data.pendingCrafts);
    PlanTreeNode const root = builder.Build(recipe);

    // Each tree line is its own whisper so the chat frame gives every line the
    // sender prefix and timestamp; an embedded newline would not.
    if (!botAI->TellMasterNoFacing(PlayerbotTextMgr::instance().GetBotTextOrDefault(
            "rpg_professions_plan", "Crafting %item (%reason).",
            {{"%item", FormatPlanNode(root)}, {"%reason", GetCraftReason(recipe)}, {"%steps", ""}})))
        return;

    std::vector<std::string> lines;
    AppendPlanTree(lines, root, 1);
    for (std::string const& line : lines)
        botAI->TellMasterNoFacing(line);
}

// Dismount/shapeshift only once the bot is at the casting spot. Flight Form sets
// SPELL_AURA_FLY, which keeps IsFlying() true on the ground; CastSpell refuses to
// cast while flying, so a solo druid would otherwise fail every profession cast.
bool MakeReadyToCraft(PlayerbotAI* botAI, Player* bot)
{
    if (bot->IsInCombat())
        return false;

    // Any non-humanoid form blocks profession spells (SPELL_FAILED_NOT_SHAPESHIFT);
    // druids arrive here from bear/aqua/travel forms after combat and travel.
    if (bot->GetShapeshiftForm())
        botAI->RemoveShapeshift();

    botAI->Dismount();

    if (bot->IsFlying() || bot->HasUnitState(UNIT_STATE_IN_FLIGHT))
        return false;

    if (bot->isMoving())
        bot->StopMoving();
    if (!bot->IsStandState())
        bot->SetStandState(UNIT_STAND_STATE_STAND);
    return true;
}

uint32 GetEnchantId(SpellInfo const* spellInfo)
{
    for (uint8 e = 0; e < MAX_SPELL_EFFECTS; ++e)
        if (spellInfo->Effects[e].Effect == SPELL_EFFECT_ENCHANT_ITEM)
            return spellInfo->Effects[e].MiscValue;

    return 0;
}

// Core rejects the enchant when the target item is below the spell's BaseLevel
// (SPELL_FAILED_LOWLEVEL); Item::IsFitToSpellRequirements does not check it, so
// filter targets the same way (Spell.cpp, ENCHANT_ITEM level check).
bool IsFitToEnchantLevel(SpellInfo const* spellInfo, ItemTemplate const* proto)
{
    if (spellInfo->HasAttribute(SPELL_ATTR2_ALLOW_LOW_LEVEL_BUFF))
        return true;

    uint32 const requiredLevel = proto->RequiredLevel ? proto->RequiredLevel : proto->ItemLevel;
    return requiredLevel >= spellInfo->BaseLevel;
}

int8 FindUsefulEnchantSlot(Player* bot, SpellInfo const* spellInfo, StatsWeightCalculator& calculator)
{
    uint32 const enchantId = GetEnchantId(spellInfo);
    if (!enchantId)
        return -1;

    SpellItemEnchantmentEntry const* enchant = sSpellItemEnchantmentStore.LookupEntry(enchantId);
    if (!enchant || enchant->slot != PERM_ENCHANTMENT_SLOT)
        return -1;

    if (enchant->requiredSkill && (!bot->HasSkill(enchant->requiredSkill) ||
                                   bot->GetSkillValue(enchant->requiredSkill) < enchant->requiredSkillValue))
        return -1;
    if (enchant->requiredLevel > bot->GetLevel())
        return -1;

    int8 bestSlot = -1;
    float bestGain = 0.0f;
    for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
    {
        if (slot == EQUIPMENT_SLOT_TABARD || slot == EQUIPMENT_SLOT_BODY)
            continue;

        Item* item = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
        if (!item || !item->IsFitToSpellRequirements(spellInfo))
            continue;

        ItemTemplate const* proto = item->GetTemplate();
        if (!proto || !IsFitToEnchantLevel(spellInfo, proto))
            continue;

        uint32 const currentId = item->GetEnchantmentId(PERM_ENCHANTMENT_SLOT);
        float const newScore = calculator.CalculateEnchant(enchantId, proto->Delay, proto->IsRangedWeapon());
        float const oldScore =
            currentId ? calculator.CalculateEnchant(currentId, proto->Delay, proto->IsRangedWeapon()) : 0.0f;
        if (currentId && oldScore <= 0.0f)
            continue;  // the calculator cannot value this enchant; do not overwrite it
        float const gain = newScore - oldScore;
        if (newScore > 0.0f && gain > bestGain)
        {
            bestGain = gain;
            bestSlot = int8(slot);
        }
    }

    return bestSlot;
}

Item* FindEnchantTarget(Player* bot, SpellInfo const* spellInfo, bool allowGear, StatsWeightCalculator* calculator)
{
    std::vector<Item*> gear;
    std::vector<Item*> vellums;
    auto collect = [spellInfo, &gear, &vellums](Item* item)
    {
        if (!item->IsFitToSpellRequirements(spellInfo))
            return;
        ItemTemplate const* proto = item->GetTemplate();
        if (!proto || !IsFitToEnchantLevel(spellInfo, proto))
            return;
        if (item->IsArmorVellum() || item->IsWeaponVellum())
            vellums.push_back(item);
        else
            gear.push_back(item);
    };

    for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
        if (Item* item = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
            collect(item);

    for (uint8 bagSlot = INVENTORY_SLOT_BAG_START; bagSlot < INVENTORY_SLOT_BAG_END; ++bagSlot)
        if (Bag* bag = bot->GetBagByPos(bagSlot))
            for (uint32 slot = 0; slot < bag->GetBagSize(); ++slot)
                if (Item* item = bot->GetItemByPos(bagSlot, slot))
                    collect(item);

    if (!vellums.empty())
        return vellums[urand(0, uint32(vellums.size()) - 1)];

    if (!allowGear)
        return nullptr;

    uint32 const enchantId = GetEnchantId(spellInfo);
    std::vector<Item*> candidates;
    for (Item* item : gear)
    {
        uint32 const currentId = item->GetEnchantmentId(PERM_ENCHANTMENT_SLOT);
        if (!currentId)
        {
            candidates.push_back(item);
            continue;
        }

        if (!calculator || !enchantId)
            continue;

        ItemTemplate const* proto = item->GetTemplate();
        if (!proto)
            continue;

        float const newScore = calculator->CalculateEnchant(enchantId, proto->Delay, proto->IsRangedWeapon());
        float const oldScore = calculator->CalculateEnchant(currentId, proto->Delay, proto->IsRangedWeapon());
        if (oldScore > 0.0f && newScore > 0.0f && newScore > oldScore)
            candidates.push_back(item);
    }

    if (candidates.empty())
        return nullptr;

    return candidates[urand(0, uint32(candidates.size()) - 1)];
}

bool TryBasicCampfire(PlayerbotAI* botAI, Player* bot, NewRpgInfo::DoProfessions& data, uint32 focusId)
{
    if (focusId != COOKING_FIRE_FOCUS || !bot->HasSpell(BASIC_CAMPFIRE_SPELL) ||
        bot->GetSpellHistory()->HasCooldown(BASIC_CAMPFIRE_SPELL))
        return false;

    if (!MakeReadyToCraft(botAI, bot))
        return true;

    data.lastCampfire = getMSTime();
    LOG_DEBUG("playerbots", "[New RPG] {} professions casting basic campfire", bot->GetName());
    if (botAI->CastSpell(BASIC_CAMPFIRE_SPELL, bot))
        return true;

    data.lastCampfire = 0;
    return false;
}

int32 FindVendorItemSlot(Creature* vendor, uint32 itemId)
{
    VendorItemData const* items = sObjectMgr->GetNpcVendorItemList(vendor->GetEntry());
    if (!items)
        return -1;

    for (uint32 i = 0; i < items->GetItemCount(); ++i)
    {
        VendorItem const* item = items->GetItem(i);
        if (item && item->item == itemId)
            return int32(i);
    }

    return -1;
}

Item* FindLargestBagItemByEntry(Player* bot, uint32 entry)
{
    Item* best = nullptr;
    auto consider = [&best, entry](Item* item)
    {
        if (item && item->GetEntry() == entry && (!best || item->GetCount() > best->GetCount()))
            best = item;
    };

    for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
        consider(bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot));

    for (uint8 bagSlot = INVENTORY_SLOT_BAG_START; bagSlot < INVENTORY_SLOT_BAG_END; ++bagSlot)
        if (Bag* bag = bot->GetBagByPos(bagSlot))
            for (uint32 slot = 0; slot < bag->GetBagSize(); ++slot)
                consider(bot->GetItemByPos(bagSlot, slot));

    return best;
}

void InspectBagItem(PlayerbotAI* botAI, Item* item, BagSnapshot& snapshot, std::unordered_set<uint64_t>& seen)
{
    ItemTemplate const* proto = item->GetTemplate();
    if (!proto)
        return;

    snapshot.counts[proto->ItemId] += item->GetCount();
    snapshot.stacks[proto->ItemId].push_back(item->GetCount());

    auto addConversion =
        [&snapshot, &seen](uint32 spellId, uint32 inputItemId, uint32 inputCount, LootTemplate const* loot)
    {
        if (!loot)
            return;

        uint64_t const key = (uint64_t(spellId) << 32) | inputItemId;
        if (!seen.insert(key).second)
            return;

        ConversionCandidate candidate;
        candidate.spellId = spellId;
        candidate.inputItemId = inputItemId;
        candidate.inputCount = inputCount;
        CollectLootTemplateOutputs(loot, candidate.outputs);
        if (!candidate.outputs.empty())
            snapshot.conversions.push_back(std::move(candidate));
    };

    Player* bot = botAI->GetBot();
    bool const millable = NewRpgHelpers::IsMillingInput(bot, proto, item->GetCount());
    bool const prospectable = NewRpgHelpers::IsProspectingInput(bot, proto, item->GetCount());
    bool const disenchantCandidate = NewRpgHelpers::IsDisenchantCandidate(bot, proto);
    if (!millable && !prospectable && !disenchantCandidate)
        return;

    ItemUsage const usage = botAI->GetAiObjectContext()->GetValue<ItemUsage>("item usage", proto->ItemId)->Get();
    if (usage == ITEM_USAGE_QUEST || usage == ITEM_USAGE_GUILD_TASK)
        return;

    if (millable)
        addConversion(NewRpgHelpers::PROFESSION_MILLING_SPELL, proto->ItemId,
                      NewRpgHelpers::PROFESSION_CONVERSION_INPUT_COUNT,
                      LootTemplates_Milling.GetLootFor(proto->ItemId));

    if (prospectable)
        addConversion(NewRpgHelpers::PROFESSION_PROSPECTING_SPELL, proto->ItemId,
                      NewRpgHelpers::PROFESSION_CONVERSION_INPUT_COUNT,
                      LootTemplates_Prospecting.GetLootFor(proto->ItemId));

    if (disenchantCandidate && NewRpgHelpers::IsDisenchantableItem(bot, proto, usage))
        addConversion(NewRpgHelpers::PROFESSION_DISENCHANT_SPELL, proto->ItemId,
                      NewRpgHelpers::PROFESSION_DISENCHANT_INPUT_COUNT,
                      LootTemplates_Disenchant.GetLootFor(proto->DisenchantID));
}

// Items an incomplete quest still needs; crafting must not consume them.
std::unordered_map<uint32, uint32> GetQuestReservedItems(Player* bot)
{
    std::unordered_map<uint32, uint32> reserved;
    for (auto const& [questId, status] : bot->getQuestStatusMap())
    {
        if (status.Status != QUEST_STATUS_INCOMPLETE)
            continue;

        Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
        if (!quest)
            continue;

        for (uint8 i = 0; i < QUEST_ITEM_OBJECTIVES_COUNT; ++i)
            if (quest->RequiredItemId[i])
                reserved[quest->RequiredItemId[i]] += quest->RequiredItemCount[i];
    }

    return reserved;
}

void BuildBagSnapshot(PlayerbotAI* botAI, BagSnapshot& snapshot)
{
    Player* bot = botAI->GetBot();
    std::unordered_set<uint64_t> seen;
    auto inspect = [botAI, &snapshot, &seen](Item* item)
    {
        if (item)
            InspectBagItem(botAI, item, snapshot, seen);
    };

    for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
        inspect(bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot));

    for (uint8 bagSlot = INVENTORY_SLOT_BAG_START; bagSlot < INVENTORY_SLOT_BAG_END; ++bagSlot)
        if (Bag* bag = bot->GetBagByPos(bagSlot))
            for (uint32 slot = 0; slot < bag->GetBagSize(); ++slot)
                inspect(bot->GetItemByPos(bagSlot, slot));

    for (auto const& [itemId, reserved] : GetQuestReservedItems(bot))
    {
        auto const it = snapshot.counts.find(itemId);
        if (it != snapshot.counts.end())
            it->second = it->second > reserved ? it->second - reserved : 0;
    }

    GuidVector const vendors = botAI->GetAiObjectContext()->GetValue<GuidVector>("nearest npcs")->Get();
    for (ObjectGuid const guid : vendors)
    {
        Creature* vendor = botAI->GetCreature(guid);
        if (!vendor || !vendor->IsInWorld() || !vendor->IsVendor())
            continue;
        if (bot->GetDistance(vendor) > 100.0f)
            continue;

        VendorItemData const* items = sObjectMgr->GetNpcVendorItemList(vendor->GetEntry());
        if (!items)
            continue;

        float const discount = bot->GetReputationPriceDiscount(vendor);
        for (uint32 i = 0; i < items->GetItemCount(); ++i)
        {
            VendorItem const* item = items->GetItem(i);
            if (!item || !item->item || item->ExtendedCost)
                continue;

            ItemTemplate const* proto = sObjectMgr->GetItemTemplate(item->item);
            if (!proto || !proto->BuyPrice)
                continue;

            VendorOffer offer;
            offer.guid = guid;
            offer.price = uint32(std::floor(float(proto->BuyPrice) * discount));
            offer.buyCount = std::max<uint32>(1, proto->BuyCount);
            offer.stock = item->maxcount ? vendor->GetVendorItemCurrentCount(item) : std::numeric_limits<uint32>::max();
            snapshot.vendorItems[item->item].push_back(offer);
        }
    }
}

bool IsConversionFailure(NewRpgInfo const& info, uint32 spellId, uint32 inputItemId, uint32 expectedItemId)
{
    return info.failedAt && info.failedSpell == spellId && info.failedInput == inputItemId &&
           info.failedItem == expectedItemId && GetMSTimeDiffToNow(info.failedAt) < CONVERSION_FAILURE_MEMORY_MS;
}

bool IsVendorFailure(NewRpgInfo const& info, uint32 itemId)
{
    return info.failedVendorAt && info.failedVendorItem == itemId &&
           GetMSTimeDiffToNow(info.failedVendorAt) < VENDOR_FAILURE_MEMORY_MS;
}

bool IsRecipeFailure(NewRpgInfo const& info, uint32 spellId)
{
    auto const it = info.failedRecipes.find(spellId);
    return it != info.failedRecipes.end() && GetMSTimeDiffToNow(it->second) < RECIPE_FAILURE_MEMORY_MS;
}

void SeedPlanItem(CraftPlanContext& ctx, uint32 itemId)
{
    if (!ctx.plan.seeded.insert(itemId).second)
        return;

    if (auto const it = ctx.bags->counts.find(itemId); it != ctx.bags->counts.end())
        ctx.plan.available[itemId] += it->second;
    if (auto const it = ctx.bags->stacks.find(itemId); it != ctx.bags->stacks.end())
        ctx.plan.stacks[itemId] = it->second;
}

bool EnsureRecipeIngredients(CraftPlanContext& ctx, ProfessionRecipe const& recipe, uint8 depth);

bool PlanVendorPurchase(CraftPlanContext& ctx, uint32 itemId, uint32 missing)
{
    if (!missing)
        return false;

    auto const vendor = ctx.bags->vendorItems.find(itemId);
    if (vendor == ctx.bags->vendorItems.end() || IsVendorFailure(*ctx.info, itemId) ||
        ctx.plan.steps.size() >= MAX_PLAN_STEPS)
        return false;

    for (VendorOffer const& offer : vendor->second)
    {
        if (offer.stock < missing)
            continue;

        uint32 const buyCount = std::max<uint32>(1, offer.buyCount);
        uint32 const purchases = (missing + buyCount - 1) / buyCount;
        uint64 const cost = uint64(offer.price) * purchases;
        if (cost > ctx.plan.moneyBudget)
            continue;

        ctx.plan.moneyBudget -= uint32(cost);
        ctx.plan.steps.push_back({0, 0, 0, missing, itemId, offer.guid});
        LOG_DEBUG("playerbots", "[New RPG] {} plans vendor purchase {} x{} at {} copper each", ctx.bot->GetName(),
                  itemId, missing, offer.price);
        return true;
    }

    return false;
}

bool EnsureItem(CraftPlanContext& ctx, uint32 itemId, uint32 count, uint8 depth)
{
    if (!itemId || count == 0)
        return false;

    // Remember the full need, including items already in the bags, so execution can stop
    // converting once lucky rolls cover it.
    ctx.plan.required[itemId] += count;

    SeedPlanItem(ctx, itemId);
    uint32& available = ctx.plan.available[itemId];
    uint32 const fromBag = std::min(available, count);
    available -= fromBag;
    count -= fromBag;
    if (count == 0)
        return true;

    if (depth >= MAX_CRAFT_DEPTH || ctx.plan.visiting.count(itemId) || ctx.plan.steps.size() >= MAX_PLAN_STEPS)
    {
        LOG_DEBUG("playerbots", "[New RPG] {} cannot plan item {} x{}: depth {} visiting {} steps {}",
                  ctx.bot->GetName(), itemId, count, depth, ctx.plan.visiting.count(itemId), ctx.plan.steps.size());
        return false;
    }

    ctx.plan.visiting.insert(itemId);

    uint32 remaining = count;
    if (auto const index = ctx.craftIndex->find(itemId); index != ctx.craftIndex->end())
    {
        while (remaining > 0 && ctx.plan.steps.size() < MAX_PLAN_STEPS)
        {
            bool crafted = false;
            for (size_t recipeIndex : index->second)
            {
                ProfessionRecipe const& recipe = (*ctx.recipes)[recipeIndex];
                if (!recipe.outputCount)
                    continue;
                if (recipe.hasCooldown && ctx.plan.plannedSpells.count(recipe.spellId))
                    continue;

                CraftPlanContext trial = ctx;
                if (!EnsureRecipeIngredients(trial, recipe, depth + 1))
                {
                    LOG_DEBUG("playerbots", "[New RPG] {} cannot plan item {} x{}: recipe {} ingredients failed",
                              ctx.bot->GetName(), itemId, remaining, recipe.spellId);
                    continue;
                }

                NewRpgInfo::DoProfessions::CraftStep step;
                step.spellId = recipe.spellId;
                step.spellFocus = recipe.spellFocus;
                step.skillLine = recipe.skillLine;
                step.purpose = ProfessionCraftPurpose::Intermediate;
                trial.plan.steps.push_back(step);
                trial.plan.plannedSpells.insert(recipe.spellId);
                trial.plan.available[itemId] += recipe.outputCount;
                uint32 const consumed = std::min(recipe.outputCount, remaining);
                trial.plan.available[itemId] -= consumed;
                remaining -= consumed;
                ctx = std::move(trial);
                crafted = true;
                break;
            }
            if (!crafted)
                break;
        }

        if (remaining == 0)
        {
            ctx.plan.visiting.erase(itemId);
            return true;
        }
    }

    float produced = 0.0f;
    bool plannedConversion = false;
    bool probabilistic = false;
    bool lowYieldPlanned = false;
    for (ConversionCandidate const& conversion : ctx.bags->conversions)
    {
        if (produced >= float(remaining) || ctx.plan.steps.size() >= MAX_PLAN_STEPS)
            break;
        if (conversion.inputItemId == itemId)
            continue;

        auto const output = conversion.outputs.find(itemId);
        if (output == conversion.outputs.end() || output->second.expectedCount <= 0.0f)
            continue;
        if (IsConversionFailure(*ctx.info, conversion.spellId, conversion.inputItemId, itemId))
            continue;

        // Milling, Prospecting and Disenchanting target one stack and need the
        // whole input count in that stack. Consume from the largest stack and
        // promote the next one once it drops below the required count.
        SeedPlanItem(ctx, conversion.inputItemId);
        uint32& inputAvailable = ctx.plan.available[conversion.inputItemId];
        auto& stacks = ctx.plan.stacks[conversion.inputItemId];
        float const perCast = output->second.expectedCount;
        // Very low-yield outputs get one gamble per plan; high-yield ones may
        // use the remaining step budget.
        bool const lowYield = perCast < MIN_CONVERSION_EXPECTED;
        if (lowYield && lowYieldPlanned)
            continue;

        uint32 const maxCasts = lowYield ? 1 : uint32(MAX_PLAN_STEPS);
        uint32 const needed = std::min(maxCasts, std::max<uint32>(1, uint32(std::ceil(float(remaining) / perCast))));

        for (uint32 casts = 0; casts < needed && produced < float(remaining) && ctx.plan.steps.size() < MAX_PLAN_STEPS;
             ++casts)
        {
            auto stack = std::max_element(stacks.begin(), stacks.end());
            if (stack == stacks.end() || *stack < conversion.inputCount || inputAvailable < conversion.inputCount)
                break;

            *stack -= conversion.inputCount;
            inputAvailable -= conversion.inputCount;
            NewRpgInfo::DoProfessions::CraftStep step;
            step.spellId = conversion.spellId;
            step.inputItemId = conversion.inputItemId;
            step.inputCount = conversion.inputCount;
            step.expectedItemId = itemId;
            step.skillLine = GetProfessionSkillLine(conversion.spellId);
            step.purpose = ProfessionCraftPurpose::Conversion;
            step.expectedYield = perCast;
            step.variableYield = float(output->second.minCount) + 0.01f < output->second.expectedCount;
            ctx.plan.steps.push_back(step);
            produced += perCast;
            plannedConversion = true;
            if (output->second.minCount == 0)
                probabilistic = true;
            if (lowYield)
            {
                lowYieldPlanned = true;
                break;
            }
        }
    }

    ctx.plan.visiting.erase(itemId);
    if (produced >= float(remaining))
        return true;

    uint32 const missing = remaining - uint32(std::min(produced, float(remaining)));
    if (PlanVendorPurchase(ctx, itemId, missing))
        return true;

    // A chance-based conversion may not yield the exact item. Only a direct
    // reagent of the final recipe may gamble; a nested craft that cannot be
    // covered would otherwise discard the whole plan after consuming inputs.
    if (probabilistic && plannedConversion && depth == 0)
        return true;

    LOG_DEBUG("playerbots", "[New RPG] {} cannot plan item {} x{}: no craft, conversion or vendor (produced {})",
              ctx.bot->GetName(), itemId, missing, produced);
    return false;
}

bool EnsureRecipeIngredients(CraftPlanContext& ctx, ProfessionRecipe const& recipe, uint8 depth)
{
    for (uint8 r = 0; r < MAX_SPELL_REAGENTS; ++r)
        if (recipe.reagentCounts[r] && !EnsureItem(ctx, recipe.reagents[r], recipe.reagentCounts[r], depth))
            return false;

    return true;
}

bool PlanRecipe(Player* bot, NewRpgInfo const& info, ProfessionRecipe const& recipe,
                std::vector<ProfessionRecipe> const& recipes,
                std::unordered_map<uint32, std::vector<size_t>> const& craftIndex, BagSnapshot const& bags,
                uint32 moneyBudget, std::vector<NewRpgInfo::DoProfessions::CraftStep>& steps,
                std::unordered_map<uint32, uint32>& required)
{
    CraftPlanContext ctx;
    ctx.bot = bot;
    ctx.info = &info;
    ctx.recipes = &recipes;
    ctx.craftIndex = &craftIndex;
    ctx.bags = &bags;
    ctx.plan.moneyBudget = moneyBudget;

    // The recipe's own output is never a valid input for itself.
    if (recipe.outputItemId)
        ctx.plan.visiting.insert(recipe.outputItemId);

    for (uint8 r = 0; r < MAX_SPELL_REAGENTS; ++r)
    {
        if (!recipe.reagentCounts[r])
            continue;
        if (!EnsureItem(ctx, recipe.reagents[r], recipe.reagentCounts[r], 0))
        {
            LOG_DEBUG("playerbots", "[New RPG] {} plan recipe {} missing reagent {} x{}", bot->GetName(),
                      recipe.spellId, recipe.reagents[r], recipe.reagentCounts[r]);
            return false;
        }
    }

    if (ctx.plan.steps.empty())
        return false;

    steps = std::move(ctx.plan.steps);
    required = std::move(ctx.plan.required);
    return true;
}
}  // namespace

void NewRpgDoProfessionsAction::FinishProfession(NewRpgInfo& info, NewRpgInfo::DoProfessions& data,
                                                 ProfessionEndReason reason)
{
    _planDirty = false;
    _planSpellId = 0;

    if (data.started)
    {
        uint16 const currentSkill = bot->GetPureSkillValue(data.skillLine);
        if (currentSkill > data.startSkill)
            botAI->RecordProfessionSkillGain(data.skillLine, currentSkill - data.startSkill);
        botAI->RecordProfessionEnd(data.skillLine, reason);
    }

    if (!data.pendingSkillLines.empty())
    {
        uint32 const next = data.pendingSkillLines.front();
        std::vector<uint32> pending(data.pendingSkillLines.begin() + 1, data.pendingSkillLines.end());
        LOG_DEBUG("playerbots", "[New RPG] {} professions switching from {} to {} ({} remaining)", bot->GetName(),
                  data.skillLine, next, pending.size());
        info.ChangeToDoProfessions(next, std::move(pending));
        return;
    }

    info.ChangeToIdle();
}

bool NewRpgDoProfessionsAction::LearnFromTrainer(NewRpgInfo::DoProfessions& data)
{
    Creature* trainer = nullptr;
    float bestTrainerDistance = std::numeric_limits<float>::max();
    uint16 const currentSkill = bot->GetBaseSkillValue(data.skillLine);
    for (ObjectGuid const guid : AI_VALUE(GuidVector, "possible new rpg targets"))
    {
        Creature* creature = ObjectAccessor::GetCreature(*bot, guid);
        if (!creature || !creature->IsInWorld() || !creature->IsTrainer())
            continue;

        Trainer::Trainer const* trainerData = sObjectMgr->GetTrainer(creature->GetEntry());
        if (!trainerData || trainerData->GetTrainerType() != Trainer::Type::Tradeskill ||
            !trainerData->IsTrainerValidForPlayer(bot))
            continue;

        bool teachesProfession = false;
        for (Trainer::Spell const& trainerSpell : trainerData->GetSpells())
        {
            if (trainerSpell.ReqSkillLine == data.skillLine)
            {
                teachesProfession = true;
                break;
            }
        }
        if (!teachesProfession)
            continue;

        bool teachesSkill = false;
        bool teachesNewSkill = false;
        for (Trainer::Spell const& trainerSpell : trainerData->GetSpells())
        {
            if (trainerSpell.ReqSkillLine != data.skillLine && trainerSpell.ReqSkillLine != 0)
                continue;
            if (!trainerData->CanTeachSpell(bot, &trainerSpell))
                continue;

            teachesSkill = true;
            if (trainerSpell.ReqSkillRank > data.lastTrainerSkill)
                teachesNewSkill = true;
        }
        if (!teachesSkill)
            continue;

        // A skill-up can unlock a new rank before the retry window expires. Only the
        // unchanged-skill case is rate-limited, so unaffordable spells do not cause a
        // trainer visit on every tick.
        bool const recentlyVisited = data.trainerGuid == creature->GetGUID() && data.lastTrainer && !teachesNewSkill &&
                                     GetMSTimeDiffToNow(data.lastTrainer) < 5 * 60 * IN_MILLISECONDS;
        if (recentlyVisited)
            continue;

        float const distance = bot->GetDistance(creature);
        if (distance < bestTrainerDistance)
        {
            bestTrainerDistance = distance;
            trainer = creature;
        }
    }

    if (!trainer)
        return false;

    if (bot->GetDistance(trainer) > INTERACTION_DISTANCE)
    {
        LOG_DEBUG("playerbots", "[New RPG] {} professions moving to trainer {} (distance {})", bot->GetName(),
                  trainer->GetEntry(), bot->GetDistance(trainer));
        MoveWorldObjectTo(trainer->GetGUID(), 2.0f);
        return true;
    }

    LOG_DEBUG("playerbots", "[New RPG] {} professions learning from trainer {} (skill {})", bot->GetName(),
              trainer->GetEntry(), data.skillLine);
    data.trainerGuid = trainer->GetGUID();
    data.lastTrainer = getMSTime();
    data.lastTrainerSkill = currentSkill;
    bot->SetSelection(trainer->GetGUID());
    size_t const spellsBefore = bot->GetSpellMap().size();
    botAI->DoSpecificAction("trainer", Event("trainer", "learn"), true);
    size_t const spellsAfter = bot->GetSpellMap().size();
    botAI->RecordProfessionTrainerVisit(
        data.skillLine, spellsAfter > spellsBefore ? uint32(spellsAfter - spellsBefore) : 0u);
    return true;
}

bool NewRpgDoProfessionsAction::HandleLootWait(NewRpgInfo::DoProfessions& data)
{
    if (!data.lootWaitStart)
        return false;

    uint32 const elapsed = GetMSTimeDiffToNow(data.lootWaitStart);
    if (bot->GetLootGUID())
    {
        if (elapsed >= CONVERSION_LOOT_TIMEOUT_MS)
            botAI->DoSpecificAction("release loot", Event(), true);

        // A lost release response must not freeze the whole profession status.
        if (elapsed < CONVERSION_LOOT_HARD_TIMEOUT_MS)
            return true;

        LOG_DEBUG("playerbots", "[New RPG] {} loot window still open after {} ms; continuing", bot->GetName(), elapsed);
    }

    bool const success = bot->GetItemCount(data.lootWaitItem, false) > data.lootWaitCount;
    if (!success && elapsed < CONVERSION_GRACE_MS)
        return true;

    if (!success)
    {
        botAI->rpgInfo.failedSpell = data.lootWaitSpell;
        botAI->rpgInfo.failedInput = data.lootWaitInput;
        botAI->rpgInfo.failedItem = data.lootWaitItem;
        botAI->rpgInfo.failedAt = getMSTime();
        LOG_DEBUG("playerbots", "[New RPG] {} professions conversion {} on item {} did not yield item {}",
                  bot->GetName(), data.lootWaitSpell, data.lootWaitInput, data.lootWaitItem);
    }
    else if (botAI->rpgInfo.failedSpell == data.lootWaitSpell && botAI->rpgInfo.failedInput == data.lootWaitInput &&
             botAI->rpgInfo.failedItem == data.lootWaitItem)
    {
        botAI->rpgInfo.failedSpell = 0;
        botAI->rpgInfo.failedInput = 0;
        botAI->rpgInfo.failedItem = 0;
        botAI->rpgInfo.failedAt = 0;
    }

    // The conversion loot may have unlocked a better recipe; re-select before
    // running the next pending step.
    _planDirty = true;

    data.lootWaitStart = 0;
    data.lootWaitSpell = 0;
    data.lootWaitInput = 0;
    data.lootWaitItem = 0;
    data.lootWaitCount = 0;
    return true;
}

bool NewRpgDoProfessionsAction::SellToNearestVendor(NewRpgInfo::DoProfessions& data)
{
    GuidVector const nearest = botAI->GetAiObjectContext()->GetValue<GuidVector>("nearest npcs")->Get();
    Creature* vendor = nullptr;
    for (ObjectGuid const guid : nearest)
    {
        Creature* candidate = botAI->GetCreature(guid);
        if (candidate && candidate->IsInWorld() && candidate->IsVendor() && !candidate->IsHostileTo(bot) &&
            bot->GetDistance(candidate) <= 100.0f)
        {
            vendor = candidate;
            break;
        }
    }

    if (!vendor)
    {
        LOG_DEBUG("playerbots", "[New RPG] {} bags full and no vendor within 100 yards", bot->GetName());
        return false;
    }

    if (bot->GetDistance(vendor) > INTERACTION_DISTANCE)
    {
        LOG_DEBUG("playerbots", "[New RPG] {} bags full, moving to vendor {} (distance {})", bot->GetName(),
                  vendor->GetName(), bot->GetDistance(vendor));
        MoveWorldObjectTo(vendor->GetGUID(), 2.0f);
        return true;
    }

    LOG_DEBUG("playerbots", "[New RPG] {} bags full, selling to vendor {}", bot->GetName(), vendor->GetName());
    data.bagFullSellAt = getMSTime();
    botAI->DoSpecificAction("sell", Event("rpg action", "vendor"), true);
    return true;
}

bool NewRpgDoProfessionsAction::RunPendingCrafts(NewRpgInfo::DoProfessions& data)
{
    NewRpgInfo::DoProfessions::CraftStep const step = data.pendingCrafts.front();

    LOG_TRACE("playerbots", "[New RPG] {} pending step {}/{} spell {} focus {} input {}x{} expect {}", bot->GetName(),
              1, data.pendingCrafts.size(), step.spellId, step.spellFocus, step.inputItemId, step.inputCount,
              step.expectedItemId);

    // Earlier conversions can roll above the minimum yield; skip the rest once the plan's need is met.
    if (step.purpose == ProfessionCraftPurpose::Conversion)
    {
        auto const required = data.planRequired.find(step.expectedItemId);
        if (required != data.planRequired.end() &&
            bot->GetItemCount(step.expectedItemId, false) >= required->second)
        {
            LOG_DEBUG("playerbots", "[New RPG] {} conversion {} no longer needed: {} has {}", bot->GetName(),
                      step.spellId, step.expectedItemId, bot->GetItemCount(step.expectedItemId, false));
            data.pendingCrafts.erase(data.pendingCrafts.begin());
            return true;
        }
    }

    auto failVendor = [this, &data, step](char const* reason)
    {
        LOG_DEBUG("playerbots", "[New RPG] {} vendor purchase of {} x{} failed: {}", bot->GetName(),
                  step.expectedItemId, step.inputCount, reason);
        botAI->rpgInfo.failedVendorItem = step.expectedItemId;
        botAI->rpgInfo.failedVendorAt = getMSTime();
        data.pendingCrafts.clear();
        return false;
    };

    if (!step.spellId)
    {
        ItemTemplate const* proto = sObjectMgr->GetItemTemplate(step.expectedItemId);
        if (!proto)
            return failVendor("unknown item");

        Creature* vendor = step.vendorGuid.IsEmpty() ? nullptr : ObjectAccessor::GetCreature(*bot, step.vendorGuid);
        if (!vendor || !vendor->IsInWorld() || !vendor->IsVendor() ||
            FindVendorItemSlot(vendor, step.expectedItemId) < 0)
        {
            vendor = nullptr;
            GuidVector const vendors = botAI->GetAiObjectContext()->GetValue<GuidVector>("nearest npcs")->Get();
            for (ObjectGuid const guid : vendors)
            {
                Creature* candidate = botAI->GetCreature(guid);
                if (candidate && candidate->IsInWorld() && candidate->IsVendor() &&
                    bot->GetDistance(candidate) <= 100.0f && FindVendorItemSlot(candidate, step.expectedItemId) >= 0)
                {
                    vendor = candidate;
                    break;
                }
            }
        }

        if (!vendor)
            return failVendor("no nearby vendor sells it");

        data.pendingCrafts.front().vendorGuid = vendor->GetGUID();
        if (bot->GetDistance(vendor) > INTERACTION_DISTANCE)
        {
            MoveWorldObjectTo(vendor->GetGUID(), 2.0f);
            return true;
        }

        int32 const slot = FindVendorItemSlot(vendor, step.expectedItemId);
        VendorItemData const* items = vendor->GetVendorItems();
        VendorItem const* vendorItem = items && slot >= 0 ? items->GetItem(slot) : nullptr;
        if (!vendorItem)
            return failVendor("vendor slot missing");

        // Clear any stale list-inventory entry so the core uses the vendor we pass.
        bot->GetSession()->SetCurrentVendor(0);

        botAI->DoSpecificAction("sell", Event("rpg action", "vendor"), true);

        uint32 const buyCount = std::max<uint32>(1, proto->BuyCount);
        uint32 const unitPrice = uint32(std::floor(float(proto->BuyPrice) * bot->GetReputationPriceDiscount(vendor)));
        uint32 purchased = 0;
        while (purchased < step.inputCount)
        {
            uint32 const budget = AI_VALUE2(uint32, "free money for", uint32(NeedMoneyFor::tradeskill));
            if (unitPrice > budget)
                return failVendor("tradeskill budget too low");

            if (vendorItem->maxcount && vendor->GetVendorItemCurrentCount(vendorItem) < buyCount)
                return failVendor("vendor out of stock");

            uint32 const before = bot->GetItemCount(step.expectedItemId, false);
            // The core returns false for unlimited-stock items even when the
            // purchase succeeds, so judge success by the item count.
            bot->BuyItemFromVendorSlot(vendor->GetGUID(), uint32(slot), step.expectedItemId, 1, NULL_BAG, NULL_SLOT);

            uint32 const after = bot->GetItemCount(step.expectedItemId, false);
            if (after <= before)
                return failVendor("core purchase rejected");
            purchased += after - before;
        }

        // Pick up useful vendor recipes/reagents, including odd-currency items that
        // the exact planner purchase cannot represent.
        botAI->DoSpecificAction("buy", Event("rpg action", "vendor"), true);

        data.pendingCrafts.erase(data.pendingCrafts.begin());
        LOG_DEBUG("playerbots", "[New RPG] {} bought {} x{}", bot->GetName(), step.expectedItemId, purchased);
        botAI->RecordProfessionVendorPurchase(data.skillLine, purchased);
        return true;
    }

    SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(step.spellId);
    if (!spellInfo || !bot->HasSpell(step.spellId))
    {
        LOG_DEBUG("playerbots", "[New RPG] {} clearing pending: spell {} missing", bot->GetName(), step.spellId);
        data.pendingCrafts.clear();
        return false;
    }

    // A dependency cast can briefly be on cooldown; wait instead of throwing the plan away.
    if (bot->GetSpellHistory()->HasCooldown(step.spellId))
        return true;

    for (uint8 t = 0; t < 2; ++t)
    {
        if (spellInfo->Totem[t] && !bot->HasItemCount(spellInfo->Totem[t], 1, false))
        {
            LOG_DEBUG("playerbots", "[New RPG] {} clearing pending: missing tool item {}", bot->GetName(),
                      spellInfo->Totem[t]);
            data.pendingCrafts.clear();
            return false;
        }

        if (spellInfo->TotemCategory[t] && !bot->HasItemTotemCategory(spellInfo->TotemCategory[t]))
        {
            LOG_DEBUG("playerbots", "[New RPG] {} clearing pending: missing tool category {}", bot->GetName(),
                      spellInfo->TotemCategory[t]);
            data.pendingCrafts.clear();
            return false;
        }
    }

    Item* inputItem = nullptr;
    if (step.inputItemId)
    {
        inputItem = FindLargestBagItemByEntry(bot, step.inputItemId);
        if (!inputItem || inputItem->GetCount() < step.inputCount)
        {
            LOG_DEBUG("playerbots", "[New RPG] {} clearing pending: missing input item {} x{}", bot->GetName(),
                      step.inputItemId, step.inputCount);
            data.pendingCrafts.clear();
            return false;
        }

        ItemTemplate const* proto = inputItem->GetTemplate();
        if (!proto)
        {
            data.pendingCrafts.clear();
            return false;
        }

        if (step.spellId == NewRpgHelpers::PROFESSION_MILLING_SPELL &&
            proto->RequiredSkillRank > bot->GetSkillValue(SKILL_INSCRIPTION))
        {
            LOG_DEBUG("playerbots", "[New RPG] {} clearing pending: inscription skill too low to mill {}",
                      bot->GetName(), step.inputItemId);
            data.pendingCrafts.clear();
            return false;
        }
        if (step.spellId == NewRpgHelpers::PROFESSION_PROSPECTING_SPELL &&
            proto->RequiredSkillRank > bot->GetSkillValue(SKILL_JEWELCRAFTING))
        {
            LOG_DEBUG("playerbots", "[New RPG] {} clearing pending: jewelcrafting skill too low to prospect {}",
                      bot->GetName(), step.inputItemId);
            data.pendingCrafts.clear();
            return false;
        }

        if (step.spellId == NewRpgHelpers::PROFESSION_DISENCHANT_SPELL)
        {
            ItemUsage const usage = AI_VALUE2(ItemUsage, "item usage", step.inputItemId);
            if (!NewRpgHelpers::IsDisenchantableItem(bot, proto, usage))
            {
                LOG_DEBUG("playerbots", "[New RPG] {} clearing pending: input item {} no longer disenchantable",
                          bot->GetName(), step.inputItemId);
                data.pendingCrafts.clear();
                return false;
            }
        }
    }
    else
    {
        for (uint8 r = 0; r < MAX_SPELL_REAGENTS; ++r)
        {
            if (spellInfo->ReagentCount[r] &&
                !bot->HasItemCount(spellInfo->Reagent[r], spellInfo->ReagentCount[r], false))
            {
                LOG_DEBUG("playerbots", "[New RPG] {} clearing pending: missing reagent {} x{}", bot->GetName(),
                          spellInfo->Reagent[r], spellInfo->ReagentCount[r]);
                data.pendingCrafts.clear();
                return false;
            }
        }
    }

    switch (EnsureSpellFocus(data, step.spellFocus))
    {
        case SpellFocusState::Ready:
            break;
        case SpellFocusState::Waiting:
            return true;
        case SpellFocusState::Unavailable:
            data.pendingCrafts.clear();
            return false;
    }

    if (!MakeReadyToCraft(botAI, bot))
        return true;

    data.spellId = step.spellId;
    data.lastCast = getMSTime();
    ++data.casts;

    // Sample before the cast: a fast loot store can add the item during CastSpell.
    uint32 const expectedBefore = step.inputItemId ? bot->GetItemCount(step.expectedItemId, false) : 0;
    PlayerbotCastAttempt attempt;
    bool const cast = step.inputItemId ? botAI->CastSpell(step.spellId, bot, inputItem, &attempt)
                                       : botAI->CastSpell(step.spellId, bot, nullptr, &attempt);
    botAI->RecordProfessionCast(step.skillLine ? step.skillLine : data.skillLine, step.spellId, cast, step.purpose,
                                attempt);
    if (!cast)
    {
        // A GCD (or an in-progress cast) is transient; keep the plan and retry.
        if (attempt.block == PlayerbotCastBlock::None &&
            (attempt.result == SPELL_FAILED_NOT_READY || attempt.result == SPELL_FAILED_SPELL_IN_PROGRESS))
        {
            LOG_DEBUG("playerbots", "[New RPG] {} professions dependency cast busy for recipe {} (result {})",
                      bot->GetName(), step.spellId, static_cast<uint32>(attempt.result));
            botAI->SetNextCheckDelay(1000);
            return true;
        }

        LOG_DEBUG("playerbots", "[New RPG] {} professions dependency cast failed for recipe {} (block {}, result {})",
                  bot->GetName(), step.spellId, static_cast<uint32>(attempt.block),
                  static_cast<uint32>(attempt.result));
        data.pendingCrafts.clear();
        botAI->SetNextCheckDelay(1000);
        return false;
    }

    data.consecutiveCastFailures = 0;

    data.pendingCrafts.erase(data.pendingCrafts.begin());
    if (step.inputItemId)
    {
        data.lootWaitStart = getMSTime();
        data.lootWaitSpell = step.spellId;
        data.lootWaitInput = step.inputItemId;
        data.lootWaitItem = step.expectedItemId;
        data.lootWaitCount = expectedBefore;
        LOG_DEBUG("playerbots", "[New RPG] {} professions conversion {} on item {} for item {}", bot->GetName(),
                  step.spellId, step.inputItemId, step.expectedItemId);
    }
    else
    {
        LOG_DEBUG("playerbots", "[New RPG] {} professions dependency recipe {} ({})", bot->GetName(), step.spellId,
                  data.skillLine);
    }

    return true;
}

NewRpgDoProfessionsAction::SpellFocusState NewRpgDoProfessionsAction::EnsureSpellFocus(NewRpgInfo::DoProfessions& data,
                                                                                       uint32 spellFocus)
{
    if (!spellFocus)
        return SpellFocusState::Ready;

    Value<ObjectGuid>* focusValue = context->GetValue<ObjectGuid>("spell focus", spellFocus);
    if (!focusValue)
    {
        LOG_ERROR("playerbots", "[New RPG] {} missing 'spell focus' value", bot->GetName());
        return SpellFocusState::Unavailable;
    }

    ObjectGuid const focusGuid = focusValue->Get();
    WorldObject* worldObject = focusGuid.IsEmpty() ? nullptr : botAI->GetWorldObject(focusGuid);
    GameObject* focus = worldObject ? worldObject->ToGameObject() : nullptr;
    SpellFocusSpawn const* cached = (!focus && !focusGuid.IsEmpty()) ? sSpellFocusMgr.Get(focusGuid) : nullptr;

    if (!focus && !cached)
    {
        if (TryBasicCampfire(botAI, bot, data, spellFocus))
            return SpellFocusState::Waiting;
        if (data.lastCampfire && GetMSTimeDiffToNow(data.lastCampfire) < CAMPFIRE_WAIT_MS)
            return SpellFocusState::Waiting;

        LOG_DEBUG("playerbots", "[New RPG] {} no spell focus {} for professions", bot->GetName(), spellFocus);
        return SpellFocusState::Unavailable;
    }

    float distance = 0.0f;
    float focusDistance = 0.0f;
    bool inRange = false;
    if (focus)
    {
        distance = bot->GetDistance(focus);
        focusDistance =
            std::max(0.5f, float(focus->GetGOInfo()->spellFocus.dist) - SPELL_FOCUS_DISTANCE_BUFFER);
        // Use the same map/transport-aware check as the server and the move
        // action. GetDistance uses world positions, which are far apart for a
        // focus on a moving transport.
        inRange = focus->IsWithinDistInMap(bot, focusDistance);
    }
    else
    {
        float const dx = cached->pos.GetPositionX() - bot->GetPositionX();
        float const dy = cached->pos.GetPositionY() - bot->GetPositionY();
        float const dz = cached->pos.GetPositionZ() - bot->GetPositionZ();
        distance = std::sqrt(dx * dx + dy * dy + dz * dz);
        focusDistance = std::max(0.5f, cached->distance - SPELL_FOCUS_DISTANCE_BUFFER);
        inRange = distance <= focusDistance;
    }

    if (!focus || !inRange)
    {
        // A campfire is better than walking more than 100 yards to an existing focus.
        bool const farAway = focus ? !focus->IsWithinDistInMap(bot, 100.0f) : distance > 100.0f;
        if (farAway && TryBasicCampfire(botAI, bot, data, spellFocus))
            return SpellFocusState::Waiting;
        if (data.lastCampfire && GetMSTimeDiffToNow(data.lastCampfire) < CAMPFIRE_WAIT_MS)
            return SpellFocusState::Waiting;

        LOG_DEBUG("playerbots", "[New RPG] {} professions moving to spell focus {} (distance {})", bot->GetName(),
                  focusGuid.ToString(), distance);
        context->GetValue<ObjectGuid>("spell focus target")->Set(focusGuid);
        botAI->DoSpecificAction("move to spell focus", Event("spell focus"), true);
        return SpellFocusState::Waiting;
    }

    return SpellFocusState::Ready;
}

bool NewRpgDoProfessionsAction::Execute(Event /*event*/)
{
    NewRpgInfo& info = botAI->rpgInfo;
    LOG_DEBUG("playerbots", "[New RPG] {} do professions execute (status {})", bot->GetName(),
              uint32(info.GetStatus()));
    auto* dataPtr = std::get_if<NewRpgInfo::DoProfessions>(&info.data);
    if (!dataPtr)
        return false;
    auto& data = *dataPtr;

    if (!bot->IsAlive() || bot->IsInCombat())
        return false;

    if (!data.skillLine || !botAI->HasSkill(SkillType(data.skillLine)))
    {
        FinishProfession(info, data, ProfessionEndReason::SkillLost);
        return true;
    }

    if (!data.started)
    {
        data.started = true;
        data.startSkill = bot->GetPureSkillValue(data.skillLine);
        botAI->RecordProfessionSession(data.skillLine);
        _planDirty = false;
        _planSpellId = 0;
    }

    // Let the current cast finish before selecting the next recipe.
    if (bot->HasUnitState(UNIT_STATE_CASTING) || bot->IsNonMeleeSpellCast(false))
        return true;

    if (bot->IsInFlight())
    {
        LOG_DEBUG("playerbots", "[New RPG] {} professions waiting: in flight", bot->GetName());
        return true;
    }

    if (HandleLootWait(data))
        return true;

    if (_planDirty)
    {
        _planDirty = false;
        data.pendingCrafts.clear();
        data.planRequired.clear();
        LOG_DEBUG("playerbots", "[New RPG] {} professions re-selecting recipe after conversion loot",
                  bot->GetName());
    }

    if (!data.pendingCrafts.empty())
    {
        // A planned step may need a free slot; empty the bags before running it.
        if (AI_VALUE(uint8, "bag space") >= 80)
        {
            bool const recentlySold =
                data.bagFullSellAt && GetMSTimeDiffToNow(data.bagFullSellAt) < BAG_FULL_SELL_RETRY_MS;
            if (!recentlySold && SellToNearestVendor(data))
                return true;

            FinishProfession(info, data, ProfessionEndReason::BagFull);
            return true;
        }

        if (!RunPendingCrafts(data))
            FinishProfession(info, data, ProfessionEndReason::CraftNotRunnable);
        else if (data.pendingCrafts.empty())
            _planSpellId = 0;
        return true;
    }

    // Recipe items picked up later are handled by the item-push trigger; this
    // covers items already in the bags when the status starts.
    if (data.casts == 0 && botAI->DoSpecificAction("learn recipe items", Event(), true))
        return true;
    if (LearnFromTrainer(data))
        return true;

    uint8 const bagSpace = AI_VALUE(uint8, "bag space");
    uint32 const skillValue = bot->GetPureSkillValue(data.skillLine);
    bool const skillMaxed = skillValue >= bot->GetMaxSkillValue(data.skillLine);

    std::unordered_map<uint32, uint32> const questReserved = GetQuestReservedItems(bot);

    // The scan only reads the bags; one count per item id is enough for the
    // whole pass instead of a bag walk for every recipe reagent.
    std::unordered_map<uint32, uint32> bagCounts;
    auto const bagCount = [&bagCounts, this](uint32 itemId) -> uint32
    {
        auto const itr = bagCounts.find(itemId);
        if (itr != bagCounts.end())
            return itr->second;

        uint32 const count = bot->GetItemCount(itemId, false);
        bagCounts.emplace(itemId, count);
        return count;
    };

    std::vector<ProfessionRecipe> allRecipes;
    std::unordered_map<uint32, std::vector<size_t>> craftIndex;
    std::vector<ProfessionRecipe> directUseful;
    std::vector<ProfessionRecipe> directSkillUp;
    std::vector<ProfessionRecipe> plannedUseful;
    std::vector<ProfessionRecipe> plannedSkillUp;

    // One calculator serves the whole scan; CalculateEnchant resets per call.
    std::optional<StatsWeightCalculator> enchantCalculator;

    for (auto const& [spellId, playerSpell] : bot->GetSpellMap())
    {
        if (!playerSpell || playerSpell->State == PLAYERSPELL_REMOVED || !playerSpell->Active)
            continue;

        SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
        if (!spellInfo)
            continue;

        SpellCraftInfo const* craft = SpellCraftCatalog::Instance().Get(spellId);
        if (!craft)
                continue;

        uint32 const outputItemId = craft->outputItemId;
        uint32 const outputCount = craft->outputCount;
        uint32 const scrollItemId = craft->scrollItemId;
        bool const noItemSpell = craft->isEnchant;
        if (!outputItemId && !noItemSpell)
            continue;

        // CREATE_ITEM_2 loot crafts replace the listed item with random loot; they are not
        // deterministic intermediates.
        if (outputItemId && craft->isLootCrafting)
            continue;

        int32 chance = 0;
        uint32 tier = 0;
        bool matchedSkillLine = false;
        bool professionSpell = false;
        uint32 professionSkillLine = 0;
        for (SpellCraftAbility const& ability : craft->abilities)
        {
            if (IsProfessionSkill(ability.skillLine) && bot->HasSkill(SkillType(ability.skillLine)))
            {
                professionSpell = true;
                if (!professionSkillLine)
                    professionSkillLine = ability.skillLine;
            }
            if (ability.skillLine == data.skillLine)
            {
                matchedSkillLine = true;
                chance =
                    std::max(chance, ItemUsageValue::CraftSkillGainChance(skillValue, ability.trivialSkillLineRankHigh,
                                                                          ability.trivialSkillLineRankLow));
                tier = std::max(tier, ability.trivialSkillLineRankLow);
            }
        }
        if (!matchedSkillLine && !professionSpell)
            continue;

        bool hasAnyReagent = false;
        bool hasReagents = true;
        uint32 reagentItems = 0;
        std::array<uint32, MAX_SPELL_REAGENTS> reagents{};
        std::array<uint8, MAX_SPELL_REAGENTS> reagentCounts{};
        for (uint8 r = 0; r < MAX_SPELL_REAGENTS; ++r)
        {
            if (!craft->reagentCounts[r])
                continue;

            hasAnyReagent = true;
            reagents[r] = craft->reagents[r];
            reagentCounts[r] = craft->reagentCounts[r];
            reagentItems += craft->reagentCounts[r];

            uint32 reserved = 0;
            if (auto const it = questReserved.find(craft->reagents[r]); it != questReserved.end())
                reserved = it->second;

            hasReagents = hasReagents && bagCount(craft->reagents[r]) >= uint32(craft->reagentCounts[r]) + reserved;
        }
        if (!hasAnyReagent || bot->GetSpellHistory()->HasCooldown(spellId))
            continue;

        bool hasTools = true;
        for (uint8 t = 0; t < 2; ++t)
        {
            if (spellInfo->Totem[t] && !bot->HasItemCount(spellInfo->Totem[t], 1, false))
            {
                hasTools = false;
                break;
            }

            if (spellInfo->TotemCategory[t] && !bot->HasItemTotemCategory(spellInfo->TotemCategory[t]))
            {
                hasTools = false;
                break;
            }
        }
        if (!hasTools)
            continue;

        bool useful = false;
        bool marketable = false;
        uint8 usefulRank = 255;
        ItemUsage usage = ITEM_USAGE_NONE;
        // Only the session's profession can be the final craft; other professions'
        // recipes stay available as planned dependencies without an item usage scan.
        if (matchedSkillLine && outputItemId)
        {
            ItemTemplate const* proto = sObjectMgr->GetItemTemplate(outputItemId);
            if (!proto)
                continue;

            usage = AI_VALUE2(ItemUsage, "item usage", outputItemId);
            usefulRank = ProfessionUsefulPolicy::GetUsefulRank(botAI, proto, usage);
            useful = usefulRank != 255;
        }
        else if (matchedSkillLine && noItemSpell && data.skillLine == SKILL_ENCHANTING)
        {
            // An equipped-enchant upgrade is useful even when the skill is maxed.
            if (!enchantCalculator)
                enchantCalculator.emplace(bot);

            if (FindUsefulEnchantSlot(bot, spellInfo, *enchantCalculator) >= 0)
            {
                useful = true;
                usefulRank = 0;
            }
        }
        else if (matchedSkillLine && scrollItemId)
        {
            // Vellums produce a tradeable scroll and still grant skill. They are
            // not useful on their own; they are ordinary skill-up recipes.
            marketable = true;
        }

        // At max skill there is no skill-up to gain. Useful outputs (including a
        // needed tool or bag) are still crafted; marketable scrolls are not.
        bool const worthwhile = useful;

        ProfessionRecipe recipe;
        recipe.spellId = spellId;
        recipe.outputItemId = outputItemId;
        recipe.outputCount = outputCount;
        recipe.skillLine = matchedSkillLine ? data.skillLine : professionSkillLine;
        recipe.chance = chance;
        recipe.tier = tier;
        recipe.reagentItems = reagentItems;
        recipe.efficiency = float(std::max(0, chance)) / 1000.0f / float(std::max<uint32>(1, reagentItems));
        recipe.usefulRank = usefulRank;
        recipe.usage = usage;
        recipe.spellFocus = craft->requiresSpellFocus;
        recipe.useful = useful;
        recipe.noItemSpell = noItemSpell;
        recipe.marketable = marketable;
        recipe.hasCooldown = craft->recoveryTime || craft->categoryRecoveryTime;
        recipe.reagents = reagents;
        recipe.reagentCounts = reagentCounts;

        size_t const recipeIndex = allRecipes.size();
        allRecipes.push_back(recipe);
        if (outputItemId)
            craftIndex[outputItemId].push_back(recipeIndex);

        // A recipe whose cast just failed is not retried immediately. Keep it in
        // the graph as a possible intermediate, but not as the next final cast.
        if (IsRecipeFailure(info, spellId))
            continue;

        // The final craft must belong to the session's profession. Other
        // professions' recipes stay in allRecipes as planned dependencies.
        if (!matchedSkillLine)
            continue;

        if (!worthwhile && (chance <= 0 || skillMaxed))
            continue;

        if (hasReagents)
            (useful ? directUseful : directSkillUp).push_back(recipe);
        else
            (useful ? plannedUseful : plannedSkillUp).push_back(recipe);
    }

    auto sortUseful = [](std::vector<ProfessionRecipe>& recipes)
    {
        std::sort(recipes.begin(), recipes.end(),
                  [](ProfessionRecipe const& left, ProfessionRecipe const& right)
                  {
                      if (left.usefulRank != right.usefulRank)
                          return left.usefulRank < right.usefulRank;
                      if (left.efficiency != right.efficiency)
                          return left.efficiency > right.efficiency;
                      if (left.chance != right.chance)
                          return left.chance > right.chance;
                      return left.tier > right.tier;
                  });
    };
    auto sortSkillUp = [](std::vector<ProfessionRecipe>& recipes)
    {
        std::sort(recipes.begin(), recipes.end(),
                  [](ProfessionRecipe const& left, ProfessionRecipe const& right)
                  {
                      if (left.efficiency != right.efficiency)
                          return left.efficiency > right.efficiency;
                      if (left.chance != right.chance)
                          return left.chance > right.chance;
                      if (left.tier != right.tier)
                          return left.tier > right.tier;
                      return left.reagentItems < right.reagentItems;
                  });
    };

    sortUseful(directUseful);
    sortUseful(plannedUseful);
    sortSkillUp(directSkillUp);
    sortSkillUp(plannedSkillUp);

    ProfessionRecipe* chosen = directUseful.empty() ? nullptr : &directUseful.front();
    bool planNeeded = false;
    if (!chosen)
    {
        BagSnapshot bags;
        bool bagsBuilt = false;
        auto ensureBags = [&]()
        {
            if (bagsBuilt)
                return;
            BuildBagSnapshot(botAI, bags);
            bagsBuilt = true;
        };

        uint32 const tradeskillBudget = AI_VALUE2(uint32, "free money for", uint32(NeedMoneyFor::tradeskill));
        auto tryPlan = [&](std::vector<ProfessionRecipe>& recipes) -> bool
        {
            for (ProfessionRecipe& recipe : recipes)
            {
                LOG_TRACE("playerbots", "[New RPG] {} plan candidate {} chance {} useful {} efficiency {} reagents {}",
                          bot->GetName(), recipe.spellId, recipe.chance, recipe.useful, recipe.efficiency,
                          recipe.reagentItems);
                std::vector<NewRpgInfo::DoProfessions::CraftStep> steps;
                std::unordered_map<uint32, uint32> required;
                if (!PlanRecipe(bot, info, recipe, allRecipes, craftIndex, bags, tradeskillBudget, steps, required))
                    continue;

                chosen = &recipe;
                planNeeded = true;
                data.pendingCrafts = std::move(steps);
                data.planRequired = std::move(required);

                bool const planChanged = recipe.spellId != _planSpellId;
                _planSpellId = recipe.spellId;
                if (planChanged)
                    AnnounceProfessionPlan(botAI, recipe, data);

                LOG_DEBUG("playerbots", "[New RPG] {} professions planned {} steps for recipe {} (skill {})",
                          bot->GetName(), data.pendingCrafts.size(), recipe.spellId, data.skillLine);
                return true;
            }
            return false;
        };

        if (!plannedUseful.empty())
        {
            ensureBags();
            tryPlan(plannedUseful);
        }

        if (!chosen && !directSkillUp.empty())
            chosen = &directSkillUp.front();

        if (!chosen && !plannedSkillUp.empty())
        {
            ensureBags();
            tryPlan(plannedSkillUp);
        }

        if (!chosen)
        {
            LOG_DEBUG("playerbots", "[New RPG] {} no professions recipe with skill-up chance and materials (skill {})",
                      bot->GetName(), data.skillLine);
            FinishProfession(info, data, ProfessionEndReason::NoMaterials);
            return true;
        }
    }

    if (bagSpace >= 100)
    {
        // Bags are full: free space at the nearest vendor before giving up.
        bool const recentlySold = data.bagFullSellAt && GetMSTimeDiffToNow(data.bagFullSellAt) < BAG_FULL_SELL_RETRY_MS;
        if (!recentlySold && SellToNearestVendor(data))
            return true;
        FinishProfession(info, data, ProfessionEndReason::BagFull);
        return true;
    }

    // Skill-up surplus respects the bag-space rule, but profession materials and
    // stock outputs may still be crafted when the bags are only nearly full.
    if (!chosen->useful && !chosen->noItemSpell && bagSpace > 80)
    {
        ItemTemplate const* output = sObjectMgr->GetItemTemplate(chosen->outputItemId);
        ItemKeepRule outputRule;
        if (output)
            outputRule = GetItemKeepRule(botAI, output, AI_VALUE2(ItemUsage, "item usage", output->ItemId));

        if (!outputRule.alwaysKeep && outputRule.keepCount == 0)
        {
            // The output is surplus, so selling stock can still make room for it.
            bool const recentlySold =
                data.bagFullSellAt && GetMSTimeDiffToNow(data.bagFullSellAt) < BAG_FULL_SELL_RETRY_MS;
            if (!recentlySold && SellToNearestVendor(data))
                return true;
            LOG_DEBUG("playerbots", "[New RPG] {} stopping professions: bags {}% and recipe {} is surplus",
                      bot->GetName(), bagSpace, chosen->spellId);
            FinishProfession(info, data, ProfessionEndReason::BagFull);
            return true;
        }
    }

    if (planNeeded)
        return true;

    if (chosen->spellId != data.spellId)
        AnnounceProfessionPlan(botAI, *chosen, data);

    _planSpellId = 0;

    switch (EnsureSpellFocus(data, chosen->spellFocus))
    {
        case SpellFocusState::Ready:
            break;
        case SpellFocusState::Waiting:
            return true;
        case SpellFocusState::Unavailable:
            FinishProfession(info, data, ProfessionEndReason::NoFocus);
            return true;
    }

    // A player stops and stands to craft; do both in the same tick so the sparse
    // random-bot schedule is not spent waiting for the next one.
    if (!MakeReadyToCraft(botAI, bot))
        return true;

    ProfessionCraftPurpose const purpose =
        chosen->useful ? ProfessionCraftPurpose::Useful : ProfessionCraftPurpose::SkillUp;

    data.spellId = chosen->spellId;
    data.lastCast = getMSTime();
    ++data.casts;
    LOG_DEBUG("playerbots",
              "[New RPG] {} professions skill {} recipe {} chance {} purpose {} tier {} efficiency {:.3f} reagents {} "
              "recipeSkill {}",
              bot->GetName(), data.skillLine, chosen->spellId, chosen->chance, ProfessionCraftPurposeName(purpose),
              chosen->tier, chosen->efficiency, chosen->reagentItems, chosen->skillLine);

    PlayerbotCastAttempt attempt;
    bool cast = false;
    if (chosen->noItemSpell)
    {
        SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(chosen->spellId);
        StatsWeightCalculator calculator(bot);
        if (spellInfo)
        {
            int8 const selfSlot = FindUsefulEnchantSlot(bot, spellInfo, calculator);
            if (selfSlot >= 0)
            {
                Item* equipped = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, selfSlot);
                if (equipped)
                {
                    LOG_DEBUG("playerbots", "[New RPG] {} professions enchanting equipped slot {} item {} ({})",
                              bot->GetName(), selfSlot, equipped->GetEntry(), equipped->GetGUID().ToString());
                    cast = botAI->CastSpell(chosen->spellId, bot, equipped, &attempt);
                }
            }
        }

        if (!cast)
        {
            // A genuine equipped-gear upgrade is still worth casting at max skill;
            // only marketable scroll production requires a vellum.
            Item* itemTarget = spellInfo ? FindEnchantTarget(bot, spellInfo, !skillMaxed, &calculator) : nullptr;
            if (!itemTarget)
            {
                // A profession perk (fur lining, embroidery, tinker) can have no
                // eligible item. Skip it instead of ending the whole session.
                LOG_DEBUG("playerbots", "[New RPG] {} professions no non-equipped item for recipe {}", bot->GetName(),
                          chosen->spellId);
                info.failedRecipes[chosen->spellId] = getMSTime();
                ++data.consecutiveCastFailures;
                if (data.consecutiveCastFailures >= MAX_PROFESSION_CAST_FAILURES)
                {
                    FinishProfession(info, data, ProfessionEndReason::NoTarget);
                    return true;
                }
                botAI->SetNextCheckDelay(1000);
                return false;
            }
            LOG_DEBUG("playerbots", "[New RPG] {} professions enchanting item {} ({}) for recipe {}", bot->GetName(),
                      itemTarget->GetEntry(), itemTarget->GetGUID().ToString(), chosen->spellId);
            cast = botAI->CastSpell(chosen->spellId, bot, itemTarget, &attempt);
        }
    }
    else
        cast = botAI->CastSpell(chosen->spellId, bot, nullptr, &attempt);

    botAI->RecordProfessionCast(chosen->skillLine, chosen->spellId, cast, purpose, attempt);

    if (cast)
    {
        data.consecutiveCastFailures = 0;
        info.failedRecipes.erase(chosen->spellId);
        return true;
    }

    ++data.consecutiveCastFailures;

    for (auto it = info.failedRecipes.begin(); it != info.failedRecipes.end();)
    {
        if (GetMSTimeDiffToNow(it->second) >= RECIPE_FAILURE_MEMORY_MS)
            it = info.failedRecipes.erase(it);
        else
            ++it;
    }
    info.failedRecipes[chosen->spellId] = getMSTime();
    LOG_DEBUG("playerbots", "[New RPG] {} professions cast failed for recipe {} (skill {}, block {}, result {})",
              bot->GetName(), chosen->spellId, data.skillLine, static_cast<uint32>(attempt.block),
              static_cast<uint32>(attempt.result));

    if (data.consecutiveCastFailures >= MAX_PROFESSION_CAST_FAILURES)
    {
        LOG_DEBUG("playerbots", "[New RPG] {} professions ending after {} consecutive cast failures", bot->GetName(),
                  data.consecutiveCastFailures);
        FinishProfession(info, data, ProfessionEndReason::CraftFailed);
        return true;
    }

    botAI->SetNextCheckDelay(1000);
    return false;
}
