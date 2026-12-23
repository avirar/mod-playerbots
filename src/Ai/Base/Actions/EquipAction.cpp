/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#include "EquipAction.h"
#include "Event.h"
#include "ItemCountValue.h"
#include "ItemPackets.h"
#include "ItemUsageValue.h"
#include "ItemVisitors.h"
#include "Playerbots.h"
#include "StatsWeightCalculator.h"
#include "WeaponLoadout.h"
#include <utility>

bool EquipAction::Execute(Event event)
{
    std::string const text = event.getParam();
    ItemIds ids = chat->parseItems(text);
    EquipItems(ids);
    return true;
}

void EquipAction::EquipItems(ItemIds ids)
{
    for (ItemIds::iterator i = ids.begin(); i != ids.end(); i++)
    {
        FindItemByIdVisitor visitor(*i);
        EquipItem(&visitor);
    }
}

// Return bagslot with smalest bag.
uint8 EquipAction::GetSmallestBagSlot()
{
    int8 curBag = 0;
    uint32 curSlots = 0;
    for (uint8 bag = INVENTORY_SLOT_BAG_START; bag < INVENTORY_SLOT_BAG_END; ++bag)
    {
        Bag const* const pBag = (Bag*)bot->GetItemByPos(INVENTORY_SLOT_BAG_0, bag);
        if (pBag)
        {
            if (curBag > 0 && curSlots < pBag->GetBagSize())
                continue;

            curBag = bag;
            curSlots = pBag->GetBagSize();
        }
        else
            return bag;
    }

    return curBag;
}

void EquipAction::EquipItem(FindItemVisitor* visitor)
{
    IterateItems(visitor);
    std::vector<Item*> items = visitor->GetResult();
    if (!items.empty())
        EquipItem(*items.begin());
}

namespace
{
void EquipToSlot(Player* bot, ObjectGuid itemGuid, uint8 slot)
{
    WorldPacket packet(CMSG_AUTOEQUIP_ITEM_SLOT, 2);
    packet << itemGuid << slot;
    WorldPackets::Item::AutoEquipItemSlot nicePacket(std::move(packet));
    nicePacket.Read();
    bot->GetSession()->HandleAutoEquipItemSlotOpcode(nicePacket);
}
}

void EquipAction::EquipItem(Item* item)
{
    uint8 bagIndex = item->GetBagSlot();
    uint8 slot = item->GetSlot();
    ItemTemplate const* itemProto = item->GetTemplate();
    uint32 itemId = itemProto->ItemId;
    uint8 invType = itemProto->InventoryType;

    // Handle ammunition separately
    if (invType == INVTYPE_AMMO)
    {
        bot->SetAmmo(itemId);
        std::ostringstream out;
        out << "equipping " << chat->FormatItem(itemProto);
        botAI->TellMaster(out);
        return;
    }

    // Handle bags first
    bool equippedBag = false;
    if (itemProto->Class == ITEM_CLASS_CONTAINER)
    {
        // Attempt to equip as a bag
        uint8 newBagSlot = GetSmallestBagSlot();

        if (newBagSlot > 0)
        {
            uint16 src = ((bagIndex << 8) | slot);
            uint16 dst = ((INVENTORY_SLOT_BAG_0 << 8) | newBagSlot);
            bot->SwapItem(src, dst);
            equippedBag = true;
        }
    }

    if (equippedBag)
    {
        std::ostringstream out;
        out << "Equipping " << chat->FormatItem(itemProto);
        botAI->TellMaster(out);
        return;
    }

    // Ranged weapons aren't handled by the rest of the weapon equip logic
    // Handle them early here to avoid issues.
    if (invType == INVTYPE_RANGED || invType == INVTYPE_THROWN || invType == INVTYPE_RANGEDRIGHT)
    {
        EquipToSlot(bot, item->GetGUID(), EQUIPMENT_SLOT_RANGED);

        std::ostringstream out;
        out << "Equipping " << chat->FormatItem(itemProto) << " in ranged slot";
        botAI->TellMaster(out);
        return;
    }

    if (WeaponLoadout::IsHandItem(itemProto))
    {
        bool const isTwoHander = (invType == INVTYPE_2HWEAPON);
        bool const canTitanGrip = bot->CanTitanGrip();
        bool const validTitanGripWeapon =
            !isTwoHander || !canTitanGrip ||
            itemProto->SubClass == ITEM_SUBCLASS_WEAPON_AXE2 ||
            itemProto->SubClass == ITEM_SUBCLASS_WEAPON_MACE2 ||
            itemProto->SubClass == ITEM_SUBCLASS_WEAPON_SWORD2;
        if (!validTitanGripWeapon)
            return;

        StatsWeightCalculator calculator(bot);
        calculator.SetItemSetBonus(false);
        calculator.SetOverflowPenalty(false);
        WeaponLoadout loadout(bot, calculator);

        WeaponLoadoutChoice const choice =
            loadout.EvaluateHandItem(itemId, item->GetItemRandomPropertyId(), item);
        if (!choice.valid || choice.score <= choice.currentScore)
            return;

        Item* oldMainHand = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_MAINHAND);
        Item* oldOffHand = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_OFFHAND);

        bool const moveOldMainHandToOffHand =
            choice.slot == EQUIPMENT_SLOT_MAINHAND && oldMainHand && bot->CanDualWield() &&
            (!WeaponLoadout::IsTwoHander(itemProto) || loadout.CanPairTwoHanderWithOffHand(itemProto)) &&
            loadout.CanUseInOffHand(oldMainHand->GetTemplate());
        float const oldMainHandOffHandScore =
            moveOldMainHandToOffHand ? loadout.ScoreItem(oldMainHand, EQUIPMENT_SLOT_OFFHAND) : 0.0f;
        Item* resultingOffHand = (choice.pairedSlot == EQUIPMENT_SLOT_OFFHAND && choice.pairedItem)
            ? choice.pairedItem : oldOffHand;
        float const resultingOffHandScore =
            resultingOffHand ? loadout.ScoreItem(resultingOffHand, EQUIPMENT_SLOT_OFFHAND) : 0.0f;

        if (choice.slot == EQUIPMENT_SLOT_OFFHAND &&
            choice.pairedSlot == EQUIPMENT_SLOT_MAINHAND && choice.pairedItem)
        {
            EquipToSlot(bot, choice.pairedItem->GetGUID(), EQUIPMENT_SLOT_MAINHAND);
            EquipToSlot(bot, item->GetGUID(), EQUIPMENT_SLOT_OFFHAND);
            std::ostringstream out;
            out << "Equipping " << chat->FormatItem(itemProto) << " in offhand";
            botAI->TellMaster(out);
        }
        else
        {
            EquipToSlot(bot, item->GetGUID(), choice.slot);
            if (choice.pairedItem && choice.pairedSlot != NULL_SLOT)
                EquipToSlot(bot, choice.pairedItem->GetGUID(), choice.pairedSlot);

            std::ostringstream out;
            out << "Equipping " << chat->FormatItem(itemProto)
                << (choice.slot == EQUIPMENT_SLOT_OFFHAND ? " in offhand" : " in main hand");
            botAI->TellMaster(out);
        }

        if (moveOldMainHandToOffHand &&
            (!oldOffHand || oldMainHandOffHandScore > resultingOffHandScore))
        {
            EquipToSlot(bot, oldMainHand->GetGUID(), EQUIPMENT_SLOT_OFFHAND);
            std::ostringstream moveMsg;
            moveMsg << "Main hand upgrade found. Moving " << chat->FormatItem(oldMainHand->GetTemplate())
                    << " to offhand";
            botAI->TellMaster(moveMsg);
        }
        return;
    }

    uint8 dstSlot = botAI->FindEquipSlot(itemProto, NULL_SLOT, true);
    if (itemProto->Class == ITEM_CLASS_QUIVER)
        if (Bag* quiver = ItemUsageValue::GetEquippedQuiver(bot))
            dstSlot = quiver->GetSlot();  // only one quiver can be equipped

    if (dstSlot == EQUIPMENT_SLOT_FINGER1 || dstSlot == EQUIPMENT_SLOT_TRINKET1)
    {
        // Handle ring/trinket dual-slot logic
        Item* const equippedItems[2] = {
            bot->GetItemByPos(INVENTORY_SLOT_BAG_0, dstSlot),
            bot->GetItemByPos(INVENTORY_SLOT_BAG_0, dstSlot + 1)
        };

        if (equippedItems[0])
        {
            if (equippedItems[1])
            {
                // Both slots are full - pick the worst item to replace, but only if new item is better
                StatsWeightCalculator calc(bot);
                calc.SetItemSetBonus(false);
                calc.SetOverflowPenalty(false);

                // Calculate new item score with random properties
                int32 newItemRandomProp = item->GetItemRandomPropertyId();
                float newItemScore = calc.CalculateItem(itemId, newItemRandomProp);

                // Calculate equipped items scores with random properties
                int32 firstRandomProp = equippedItems[0]->GetItemRandomPropertyId();
                int32 secondRandomProp = equippedItems[1]->GetItemRandomPropertyId();
                float firstItemScore = calc.CalculateItem(equippedItems[0]->GetTemplate()->ItemId, firstRandomProp);
                float secondItemScore = calc.CalculateItem(equippedItems[1]->GetTemplate()->ItemId, secondRandomProp);

                // Determine which slot (if any) should be replaced
                bool betterThanFirst = newItemScore > firstItemScore;
                bool betterThanSecond = newItemScore > secondItemScore;

                // Early return if new item is not better than either equipped item
                if (!betterThanFirst && !betterThanSecond)
                    return;

                if (betterThanFirst && betterThanSecond)
                {
                    // New item is better than both - replace the worse of the two equipped items
                    if (firstItemScore > secondItemScore)
                        dstSlot++; // Replace second slot (worse)
                    // else: keep dstSlot as-is (replace first slot)
                }
                else if (betterThanSecond)
                    dstSlot++; // Only better than second slot - replace it
            }
            else
            {
                // Second slot empty, use it
                dstSlot++;
            }
        }
    }

    // Equip the item in the chosen slot
    EquipToSlot(bot, item->GetGUID(), dstSlot);

    std::ostringstream out;
    out << "Equipping " << chat->FormatItem(itemProto);
    botAI->TellMaster(out);
}

ItemIds EquipAction::SelectInventoryItemsToEquip()
{
    CollectItemsVisitor visitor;
    IterateItems(&visitor, ITERATE_ITEMS_IN_BAGS);

    ItemIds items;
    for (auto i = visitor.items.begin(); i != visitor.items.end(); ++i)
    {
        Item* item = *i;
        if (!item)
            continue;

        ItemTemplate const* itemTemplate = item->GetTemplate();
        if (!itemTemplate)
            continue;

        //TODO Expand to Glyphs and Gems, that can be placed in equipment
        //Pre-filter non-equipable items
        if (itemTemplate->InventoryType == INVTYPE_NON_EQUIP)
            continue;

        int32 randomProperty = item->GetItemRandomPropertyId();
        uint32 itemId = item->GetTemplate()->ItemId;
        std::string itemUsageParam;
        if (randomProperty != 0)
            itemUsageParam = std::to_string(itemId) + "," + std::to_string(randomProperty);
        else
            itemUsageParam = std::to_string(itemId);

        ItemUsage usage = AI_VALUE2(ItemUsage, "item upgrade", itemUsageParam);
        if (usage == ITEM_USAGE_EQUIP || usage == ITEM_USAGE_REPLACE || usage == ITEM_USAGE_BAD_EQUIP)
            items.insert(itemId);
    }
    return items;
}

bool EquipUpgradesPacketAction::Execute(Event event)
{
    if (!sPlayerbotAIConfig.AutoEquipUpgradeLoot && !sRandomPlayerbotMgr.IsRandomBot(bot))
        return false;
    std::string const source = event.GetSource();
    if (source == "trade status")
    {
        WorldPacket p(event.getPacket());
        p.rpos(0);
        uint32 status;
        p >> status;

        if (status != TRADE_STATUS_TRADE_ACCEPT)
            return false;
    }

    else if (source == "item push result")
    {
        WorldPacket p(event.getPacket());
        p.rpos(0);
        ObjectGuid playerGuid;
        uint32 received, created, sendChatMessage, itemSlot, itemId;
        uint8 bagSlot;

        p >> playerGuid;
        p >> received;
        p >> created;
        p >> sendChatMessage;
        p >> bagSlot;
        p >> itemSlot;
        p >> itemId;

        ItemTemplate const* item = sObjectMgr->GetItemTemplate(itemId);
        if (item->InventoryType == INVTYPE_NON_EQUIP)
            return false;
    }

    ItemIds items = SelectInventoryItemsToEquip();
    EquipItems(items);
    return true;
}

bool EquipUpgradeAction::Execute(Event /*event*/)
{
    ItemIds items = SelectInventoryItemsToEquip();
    EquipItems(items);
    return true;
}
