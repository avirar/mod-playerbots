/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#include "TravelStrategy.h"
#include "Playerbots.h"

TravelStrategy::TravelStrategy(PlayerbotAI* botAI) : Strategy(botAI) {}

void TravelStrategy::InitTriggers(std::vector<TriggerNode*>& triggers)
{
    // The trip must yield to interactions (loot 6-8, gathering 5) and to the
    // new-RPG maintenance (status update 11), but still win over the new-RPG
    // movement actions (3) so a trip's direction is not replaced. Travel used to
    // sit at 12, which starved looting and the timer-driven mount action.
    triggers.push_back(
        new TriggerNode(
            "go travel finished",
            {
                NextAction("end go travel", ACTION_NORMAL + 3)
            }
        )
    );
    triggers.push_back(
        new TriggerNode(
            "go travel active",
            {
                NextAction("move to go travel destination", 3.5f)
            }
        )
    );
}
