/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#include "WeaponLoadout.h"

#include "Item.h"
#include "ItemTemplate.h"
#include "ObjectMgr.h"
#include "RandomItemMgr.h"
#include "SharedDefines.h"

namespace
{
template <typename Visitor>
void ForEachBagItem(Player* player, Visitor&& visitor)
{
    for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
        if (Item* item = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
            visitor(item);

    for (uint8 slot = INVENTORY_SLOT_BAG_START; slot < INVENTORY_SLOT_BAG_END; ++slot)
        if (Bag* bag = player->GetBagByPos(slot))
            for (uint8 i = 0; i < bag->GetBagSize(); ++i)
                if (Item* item = bag->GetItemByPos(i))
                    visitor(item);
}
}  // namespace

WeaponLoadout::WeaponLoadout(Player* player, StatsWeightCalculator& calculator)
    : player_(player), calculator_(calculator)
{
}

bool WeaponLoadout::IsHandItem(ItemTemplate const* proto)
{
    if (!proto)
        return false;

    if (proto->Class == ITEM_CLASS_WEAPON)
        return proto->InventoryType == INVTYPE_WEAPON || proto->InventoryType == INVTYPE_WEAPONMAINHAND ||
               proto->InventoryType == INVTYPE_WEAPONOFFHAND || proto->InventoryType == INVTYPE_2HWEAPON;

    return proto->Class == ITEM_CLASS_ARMOR &&
           (proto->InventoryType == INVTYPE_SHIELD || proto->InventoryType == INVTYPE_HOLDABLE);
}

bool WeaponLoadout::IsTwoHander(ItemTemplate const* proto)
{
    return proto && proto->Class == ITEM_CLASS_WEAPON && proto->InventoryType == INVTYPE_2HWEAPON;
}

bool WeaponLoadout::CanUseInMainHand(ItemTemplate const* proto) const
{
    if (!proto || !player_ || proto->Class != ITEM_CLASS_WEAPON)
        return false;

    if (proto->InventoryType != INVTYPE_WEAPON && proto->InventoryType != INVTYPE_WEAPONMAINHAND &&
        proto->InventoryType != INVTYPE_2HWEAPON)
        return false;

    if (player_->CanUseItem(proto) != EQUIP_ERR_OK)
        return false;

    return sRandomItemMgr.CanEquipWeapon(proto, player_->getClass());
}

bool WeaponLoadout::CanUseInOffHand(ItemTemplate const* proto) const
{
    if (!proto || !player_ || !IsHandItem(proto))
        return false;

    if (player_->CanUseItem(proto) != EQUIP_ERR_OK)
        return false;

    switch (proto->InventoryType)
    {
        case INVTYPE_SHIELD:
            return player_->HasSkill(SKILL_SHIELD);
        case INVTYPE_HOLDABLE:
            return true;
        case INVTYPE_WEAPON:
        case INVTYPE_WEAPONOFFHAND:
            if (!player_->CanDualWield())
                return false;
            if (proto->InventoryType == INVTYPE_WEAPON && (proto->SubClass == ITEM_SUBCLASS_WEAPON_POLEARM ||
                                                           proto->SubClass == ITEM_SUBCLASS_WEAPON_FISHING_POLE))
                return false;
            return sRandomItemMgr.CanEquipWeapon(proto, player_->getClass());
        case INVTYPE_2HWEAPON:
            if (!player_->CanDualWield() || !CanPairTwoHanderWithOffHand(proto))
                return false;
            return sRandomItemMgr.CanEquipWeapon(proto, player_->getClass());
        default:
            return false;
    }
}

bool WeaponLoadout::CanPairTwoHanderWithOffHand(ItemTemplate const* proto) const
{
    if (!IsTwoHander(proto) || !player_ || !player_->CanTitanGrip())
        return false;

    return proto->SubClass == ITEM_SUBCLASS_WEAPON_AXE2 || proto->SubClass == ITEM_SUBCLASS_WEAPON_MACE2 ||
           proto->SubClass == ITEM_SUBCLASS_WEAPON_SWORD2;
}

bool WeaponLoadout::MainHandAllowsOffHand(ItemTemplate const* proto) const
{
    if (!proto || proto->Class != ITEM_CLASS_WEAPON)
        return false;

    if (proto->SubClass == ITEM_SUBCLASS_WEAPON_POLEARM || proto->SubClass == ITEM_SUBCLASS_WEAPON_STAFF ||
        proto->SubClass == ITEM_SUBCLASS_WEAPON_FISHING_POLE)
        return false;

    if (IsTwoHander(proto))
        return CanPairTwoHanderWithOffHand(proto);

    return true;
}

float WeaponLoadout::Score(uint32 itemId, int32 randomPropertyId, int32 slot)
{
    if (!itemId || !sObjectMgr->GetItemTemplate(itemId))
        return 0.0f;

    auto const key = std::make_tuple(itemId, randomPropertyId, slot);
    auto const itr = scoreCache_.find(key);
    if (itr != scoreCache_.end())
        return itr->second;

    float const score = calculator_.CalculateItem(itemId, randomPropertyId, slot, true);
    scoreCache_.emplace(key, score);
    return score;
}

float WeaponLoadout::Score(ItemTemplate const* proto, int32 randomPropertyId, int32 slot)
{
    return proto ? Score(proto->ItemId, randomPropertyId, slot) : 0.0f;
}

float WeaponLoadout::ScoreItem(Item const* item, int32 slot)
{
    if (!item || !item->GetTemplate())
        return 0.0f;

    return Score(item->GetEntry(), item->GetItemRandomPropertyId(), slot);
}

float WeaponLoadout::ScoreLoadout(uint32 mainHandItemId, int32 mainHandRandomProperty, uint32 offHandItemId,
                                  int32 offHandRandomProperty)
{
    ItemTemplate const* mainHandProto = mainHandItemId ? sObjectMgr->GetItemTemplate(mainHandItemId) : nullptr;
    ItemTemplate const* offHandProto = offHandItemId ? sObjectMgr->GetItemTemplate(offHandItemId) : nullptr;

    if (!mainHandProto)
    {
        if (offHandProto && CanUseInOffHand(offHandProto))
            return Score(offHandItemId, offHandRandomProperty, EQUIPMENT_SLOT_OFFHAND);
        return 0.0f;
    }

    float score = Score(mainHandItemId, mainHandRandomProperty, EQUIPMENT_SLOT_MAINHAND);
    if (!offHandProto)
        return score;

    if (!MainHandAllowsOffHand(mainHandProto))
        return score;

    if (!CanUseInOffHand(offHandProto))
        return score;

    return score + Score(offHandItemId, offHandRandomProperty, EQUIPMENT_SLOT_OFFHAND);
}

Item* WeaponLoadout::EquippedItem(EquipmentSlots slot) const
{
    return player_ ? player_->GetItemByPos(INVENTORY_SLOT_BAG_0, slot) : nullptr;
}

float WeaponLoadout::ScoreEquippedLoadout()
{
    scoreCache_.clear();
    bagCacheValid_ = false;
    bagCacheExcluded_ = nullptr;
    Item* mainHand = EquippedItem(EQUIPMENT_SLOT_MAINHAND);
    Item* offHand = EquippedItem(EQUIPMENT_SLOT_OFFHAND);

    return ScoreLoadout(mainHand ? mainHand->GetEntry() : 0, mainHand ? mainHand->GetItemRandomPropertyId() : 0,
                        offHand ? offHand->GetEntry() : 0, offHand ? offHand->GetItemRandomPropertyId() : 0);
}

float WeaponLoadout::BestPartialHandScore(ItemTemplate const* proto, int32 randomPropertyId, uint8* bestSlot)
{
    float bestScore = 0.0f;
    uint8 slot = NULL_SLOT;
    if (CanUseInMainHand(proto))
    {
        float const score = Score(proto, randomPropertyId, EQUIPMENT_SLOT_MAINHAND);
        if (score > bestScore)
        {
            bestScore = score;
            slot = EQUIPMENT_SLOT_MAINHAND;
        }
    }
    if (CanUseInOffHand(proto))
    {
        float const score = Score(proto, randomPropertyId, EQUIPMENT_SLOT_OFFHAND);
        if (score > bestScore)
        {
            bestScore = score;
            slot = EQUIPMENT_SLOT_OFFHAND;
        }
    }
    if (bestSlot)
        *bestSlot = slot;
    return bestScore;
}

float WeaponLoadout::BestBagHandScore(uint8 slot, Item* excludedItem)
{
    if (slot == EQUIPMENT_SLOT_MAINHAND)
    {
        WeaponLoadoutChoice const best = FindBestOneHandInBags(excludedItem);
        return best.valid ? best.score : 0.0f;
    }

    if (slot == EQUIPMENT_SLOT_OFFHAND)
    {
        WeaponLoadoutChoice const best = FindBestOffHandInBags(excludedItem);
        return best.valid ? best.score : 0.0f;
    }

    return 0.0f;
}

void WeaponLoadout::EnsureBagChoices(Item* excludedItem)
{
    if (bagCacheValid_ && bagCacheExcluded_ == excludedItem)
        return;

    bagCacheValid_ = true;
    bagCacheExcluded_ = excludedItem;
    bagMainChoice_ = WeaponLoadoutChoice();
    bagOffChoice_ = WeaponLoadoutChoice();
    if (!player_)
        return;

    ForEachBagItem(player_,
                   [&](Item* item)
                   {
                       if (!item || item == excludedItem || !item->GetTemplate())
                           return;
                       ItemTemplate const* proto = item->GetTemplate();
                       if (!IsTwoHander(proto) && CanUseInMainHand(proto) && MainHandAllowsOffHand(proto))
                       {
                           float const score =
                               Score(proto->ItemId, item->GetItemRandomPropertyId(), EQUIPMENT_SLOT_MAINHAND);
                           if (!bagMainChoice_.valid || score > bagMainChoice_.score)
                           {
                               bagMainChoice_.valid = true;
                               bagMainChoice_.score = score;
                               bagMainChoice_.itemId = proto->ItemId;
                               bagMainChoice_.randomPropertyId = item->GetItemRandomPropertyId();
                               bagMainChoice_.slot = EQUIPMENT_SLOT_MAINHAND;
                               bagMainChoice_.item = item;
                           }
                       }
                       if (CanUseInOffHand(proto))
                       {
                           float const score =
                               Score(proto->ItemId, item->GetItemRandomPropertyId(), EQUIPMENT_SLOT_OFFHAND);
                           if (!bagOffChoice_.valid || score > bagOffChoice_.score)
                           {
                               bagOffChoice_.valid = true;
                               bagOffChoice_.score = score;
                               bagOffChoice_.itemId = proto->ItemId;
                               bagOffChoice_.randomPropertyId = item->GetItemRandomPropertyId();
                               bagOffChoice_.slot = EQUIPMENT_SLOT_OFFHAND;
                               bagOffChoice_.item = item;
                           }
                       }
                   });
}

WeaponLoadoutChoice WeaponLoadout::FindBestOffHandInBags(Item* excludedItem)
{
    EnsureBagChoices(excludedItem);
    return bagOffChoice_;
}

WeaponLoadoutChoice WeaponLoadout::FindBestOneHandInBags(Item* excludedItem)
{
    EnsureBagChoices(excludedItem);
    return bagMainChoice_;
}

WeaponLoadoutChoice WeaponLoadout::EvaluateHandItem(uint32 itemId, int32 randomPropertyId, Item* excludedItem)
{
    WeaponLoadoutChoice result;
    if (!player_)
        return result;

    ItemTemplate const* proto = sObjectMgr->GetItemTemplate(itemId);
    if (!proto || !IsHandItem(proto))
        return result;

    Item* mainHandItem = EquippedItem(EQUIPMENT_SLOT_MAINHAND);
    Item* offHandItem = EquippedItem(EQUIPMENT_SLOT_OFFHAND);
    ItemTemplate const* mainHandProto = mainHandItem ? mainHandItem->GetTemplate() : nullptr;
    ItemTemplate const* offHandProto = offHandItem ? offHandItem->GetTemplate() : nullptr;

    result.currentScore = ScoreEquippedLoadout();

    auto consider = [&](uint8 slot, uint32 mainHandItemId, int32 mainHandProp, uint32 offHandItemId, int32 offHandProp,
                        Item* pairedItem, uint8 pairedSlot, Item* replacedItem)
    {
        float const score = ScoreLoadout(mainHandItemId, mainHandProp, offHandItemId, offHandProp);
        if (!result.valid || score > result.score)
        {
            result.valid = true;
            result.score = score;
            result.itemId = itemId;
            result.randomPropertyId = randomPropertyId;
            result.slot = slot;
            result.pairedItem = pairedItem;
            result.pairedSlot = pairedSlot;
            result.replacedItem = replacedItem;
        }
    };

    auto currentMainHand = [&]() { return mainHandItem ? mainHandItem->GetEntry() : 0; };
    auto currentMainHandProp = [&]() { return mainHandItem ? mainHandItem->GetItemRandomPropertyId() : 0; };
    auto currentOffHand = [&]() { return offHandItem ? offHandItem->GetEntry() : 0; };
    auto currentOffHandProp = [&]() { return offHandItem ? offHandItem->GetItemRandomPropertyId() : 0; };

    bool const canMainHand = CanUseInMainHand(proto);
    bool const canOffHand = CanUseInOffHand(proto);

    if (IsTwoHander(proto))
    {
        if (canMainHand)
        {
            uint32 pairedOffHandId = 0;
            int32 pairedOffHandProp = 0;
            if (CanPairTwoHanderWithOffHand(proto) && offHandItem && offHandProto && CanUseInOffHand(offHandProto))
            {
                pairedOffHandId = currentOffHand();
                pairedOffHandProp = currentOffHandProp();
            }
            consider(EQUIPMENT_SLOT_MAINHAND, itemId, randomPropertyId, pairedOffHandId, pairedOffHandProp, nullptr,
                     NULL_SLOT, mainHandItem);
        }

        if (canOffHand && mainHandItem && MainHandAllowsOffHand(mainHandProto))
        {
            consider(EQUIPMENT_SLOT_OFFHAND, currentMainHand(), currentMainHandProp(), itemId, randomPropertyId,
                     nullptr, NULL_SLOT, offHandItem);
        }

        return result;
    }

    if (canMainHand)
    {
        Item* pairedOffHandItem = nullptr;
        ItemTemplate const* pairedOffHandProto = nullptr;
        int32 pairedOffHandProp = 0;

        if (MainHandAllowsOffHand(proto))
        {
            if (offHandItem && offHandProto && CanUseInOffHand(offHandProto))
            {
                pairedOffHandProto = offHandProto;
                pairedOffHandProp = currentOffHandProp();
            }
            else
            {
                WeaponLoadoutChoice bagOffHand = FindBestOffHandInBags(excludedItem);
                if (bagOffHand.valid)
                {
                    pairedOffHandItem = bagOffHand.item;
                    pairedOffHandProto = sObjectMgr->GetItemTemplate(bagOffHand.itemId);
                    pairedOffHandProp = bagOffHand.randomPropertyId;
                }
            }
        }

        bool const replacingTwoHander =
            mainHandProto && IsTwoHander(mainHandProto) && !CanPairTwoHanderWithOffHand(mainHandProto);
        if (!replacingTwoHander || pairedOffHandProto)
        {
            uint32 const pairedOffHandId = pairedOffHandProto ? pairedOffHandProto->ItemId : 0;
            uint8 const pairedSlot = pairedOffHandItem ? uint8(EQUIPMENT_SLOT_OFFHAND) : uint8(NULL_SLOT);
            consider(EQUIPMENT_SLOT_MAINHAND, itemId, randomPropertyId, pairedOffHandId, pairedOffHandProp,
                     pairedOffHandItem, pairedSlot, mainHandItem);
        }
    }

    if (canOffHand)
    {
        if (!mainHandItem)
        {
            if (!canMainHand)
                consider(EQUIPMENT_SLOT_OFFHAND, 0, 0, itemId, randomPropertyId, nullptr, NULL_SLOT, offHandItem);
        }
        else if (MainHandAllowsOffHand(mainHandProto))
        {
            consider(EQUIPMENT_SLOT_OFFHAND, currentMainHand(), currentMainHandProp(), itemId, randomPropertyId,
                     nullptr, NULL_SLOT, offHandItem);
        }
        else if (!canMainHand)
        {
            WeaponLoadoutChoice bagMainHand = FindBestOneHandInBags(excludedItem);
            if (bagMainHand.valid)
            {
                consider(EQUIPMENT_SLOT_OFFHAND, bagMainHand.itemId, bagMainHand.randomPropertyId, itemId,
                         randomPropertyId, bagMainHand.item, EQUIPMENT_SLOT_MAINHAND, mainHandItem);
            }
        }
    }

    return result;
}
