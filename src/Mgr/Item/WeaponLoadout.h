/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#ifndef PLAYERBOTS_WEAPONLOADOUT_H
#define PLAYERBOTS_WEAPONLOADOUT_H

#include "Player.h"
#include "StatsWeightCalculator.h"

#include <map>
#include <tuple>

struct ItemTemplate;
class Item;

struct WeaponLoadoutChoice
{
    bool valid = false;
    float score = 0.0f;
    float currentScore = 0.0f;
    uint32 itemId = 0;
    int32 randomPropertyId = 0;
    uint8 slot = NULL_SLOT;
    Item* item = nullptr;
    Item* pairedItem = nullptr;
    uint8 pairedSlot = NULL_SLOT;
    Item* replacedItem = nullptr;
};

class WeaponLoadout
{
public:
    WeaponLoadout(Player* player, StatsWeightCalculator& calculator);

    [[nodiscard]] static bool IsHandItem(ItemTemplate const* proto);
    [[nodiscard]] static bool IsTwoHander(ItemTemplate const* proto);
    [[nodiscard]] bool CanUseInMainHand(ItemTemplate const* proto) const;
    [[nodiscard]] bool CanUseInOffHand(ItemTemplate const* proto) const;
    [[nodiscard]] bool CanPairTwoHanderWithOffHand(ItemTemplate const* proto) const;
    [[nodiscard]] bool MainHandAllowsOffHand(ItemTemplate const* proto) const;

    float Score(uint32 itemId, int32 randomPropertyId, int32 slot);
    float Score(ItemTemplate const* proto, int32 randomPropertyId, int32 slot);
    float ScoreItem(Item const* item, int32 slot);
    float ScoreLoadout(uint32 mainHandItemId, int32 mainHandRandomProperty, uint32 offHandItemId,
                       int32 offHandRandomProperty);
    float ScoreEquippedLoadout();
    float BestPartialHandScore(ItemTemplate const* proto, int32 randomPropertyId, uint8* bestSlot = nullptr);
    float BestBagHandScore(uint8 slot, Item* excludedItem = nullptr);

    [[nodiscard]] WeaponLoadoutChoice EvaluateHandItem(uint32 itemId, int32 randomPropertyId,
                                                       Item* excludedItem = nullptr);

private:
    [[nodiscard]] Item* EquippedItem(EquipmentSlots slot) const;
    void EnsureBagChoices(Item* excludedItem);
    [[nodiscard]] WeaponLoadoutChoice FindBestOffHandInBags(Item* excludedItem);
    [[nodiscard]] WeaponLoadoutChoice FindBestOneHandInBags(Item* excludedItem);

private:
    Player* player_;
    StatsWeightCalculator& calculator_;
    std::map<std::tuple<uint32, int32, int32>, float> scoreCache_;
    bool bagCacheValid_ = false;
    Item* bagCacheExcluded_ = nullptr;
    WeaponLoadoutChoice bagMainChoice_;
    WeaponLoadoutChoice bagOffChoice_;
};

#endif
