/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#include "TravelAction.h"
#include "GoTravelValue.h"
#include "LastMovementValue.h"
#include "PlayerbotTextMgr.h"
#include "Playerbots.h"

void GoTravel::Start(PlayerbotAI* botAI, WorldPosition const& destination, std::string const& name)
{
    GoTravelInfo& before = botAI->GetAiObjectContext()->GetValue<GoTravelInfo&>("go travel")->Get();

    // A new destination during a trip keeps the follow state from before the first destination.
    bool const restoreFollow =
        before.active ? before.restoreFollow : botAI->HasStrategy("follow", BOT_STATE_NON_COMBAT);

    // Add the travel strategy without removing follow: a strategy removal rebuilds the
    // default set, which re-adds new rpg/grind/quest and starves the travel action.
    if (!botAI->HasStrategy("travel", BOT_STATE_NON_COMBAT))
        botAI->ChangeStrategy("+travel", BOT_STATE_NON_COMBAT);

    GoTravelInfo& info = botAI->GetAiObjectContext()->GetValue<GoTravelInfo&>("go travel")->Get();
    info.restoreFollow = restoreFollow;
    info.destination = destination;
    info.name = name;
    info.active = true;

    // A new trip must not inherit the RPG stuck counters. The destination can be the
    // same as the previous one, so MoveFarTo would not clear them, and a stale timer
    // would teleport the bot on the first tick.
    botAI->rpgInfo.SetMoveFarTo(destination);

    // Do not inherit a ride from the previous trip. If the bot left a lift after a failed
    // boarding, `lastTransportEntry` marks that lift completed on the first tick, and the
    // new route then skips its boarding point entirely.
    LastMovement& lastMove = botAI->GetAiObjectContext()->GetValue<LastMovement&>("last movement")->Get();
    lastMove.lastTransportEntry = 0;
    lastMove.lastCompletedTransportEntry = 0;
    lastMove.rideBoardedAt = WorldPosition();
    lastMove.rideSettled = false;

    LOG_INFO("playerbots", "[GoTravel] {} start '{}' map{} ({:.0f},{:.0f},{:.0f})", botAI->GetBot()->GetName(),
             name, destination.GetMapId(), destination.GetPositionX(), destination.GetPositionY(),
             destination.GetPositionZ());
}

void GoTravel::End(PlayerbotAI* botAI, bool restoreFollow)
{
    GoTravelInfo& info = botAI->GetAiObjectContext()->GetValue<GoTravelInfo&>("go travel")->Get();
    bool const addFollow = restoreFollow && info.active && info.restoreFollow;

    LOG_INFO("playerbots", "[GoTravel] {} end restoreFollow={} wasActive={}", botAI->GetBot()->GetName(),
             addFollow, info.active);
    info = GoTravelInfo();

    botAI->ChangeStrategy(addFollow ? "-travel,+follow" : "-travel", BOT_STATE_NON_COMBAT);
}

bool GoTravel::IsActive(PlayerbotAI* botAI)
{
    return botAI->GetAiObjectContext()->GetValue<GoTravelInfo&>("go travel")->Get().active;
}

bool MoveToGoTravelDestinationAction::Execute(Event /*event*/)
{
    MoveFarTo(AI_VALUE(GoTravelInfo&, "go travel").destination);

    // Return true also while a spline runs. Thus movement with a lower relevance (new rpg) does not
    // change the direction of the bot during the trip.
    return true;
}

bool MoveToGoTravelDestinationAction::isUseful()
{
    if (!AI_VALUE(GoTravelInfo&, "go travel").active)
        return false;

    // Relevance 3.5 lets the loot chain (6-8) win, but the travel action is
    // still useful and re-dispatches between "move to loot" passes - the bot
    // then oscillates between the trip and the corpse. Do not offer the travel
    // action at all while a loot target is available: the loot chain owns the
    // movement until the stack is empty, then travel resumes.
    return !AI_VALUE(bool, "has available loot") && !AI_VALUE(bool, "can loot");
}

bool EndGoTravelAction::Execute(Event /*event*/)
{
    // A lift/boat is still moving the bot. Do not end the trip at a point that the transport
    // happens to pass: the bot must disembark first, or it ends the trip standing on the car.
    if (bot->GetTransport())
        return false;

    GoTravelInfo const& info = AI_VALUE(GoTravelInfo&, "go travel");

    if (info.active)
        botAI->TellMasterNoFacing(PlayerbotTextMgr::instance().GetBotTextOrDefault(
            "go_travel_arrived", "Arrived at %destination", {{"%destination", info.name}}));

    GoTravel::End(botAI, true);
    return true;
}

bool MoveToDarkPortalAction::Execute(Event /*event*/)
{
    if (bot->GetGroup())
    {
        if (bot->GetGroup()->GetLeaderGUID() != bot->GetGUID() &&
            !GET_PLAYERBOT_AI(GET_PLAYERBOT_AI(bot)->GetGroupLeader()))
            return false;
    }

    if (bot->GetLevel() > 57)
    {
        if ((bot->GetTeamId() == TEAM_ALLIANCE && bot->GetQuestStatus(10119) == QUEST_STATUS_NONE) ||
            (bot->GetTeamId() == TEAM_HORDE && bot->GetQuestStatus(9407) == QUEST_STATUS_NONE))
        {
            if (!bot->IsInCombat())
            {
                if (bot->GetTeamId() == TEAM_ALLIANCE)
                {
                    Quest const* quest = sObjectMgr->GetQuestTemplate(10119);
                    CreatureData const* creatureData = sRandomPlayerbotMgr.GetCreatureDataByEntry(16841);
                    if (quest && creatureData)
                    {
                        auto creatureBounds =
                            bot->GetMap()->GetCreatureBySpawnIdStore().equal_range(creatureData->spawnId);
                        if (creatureBounds.first != creatureBounds.second)
                            bot->AddQuest(quest, creatureBounds.first->second);
                    }
                }
                else
                {
                    Quest const* quest = sObjectMgr->GetQuestTemplate(9407);
                    CreatureData const* creatureData = sRandomPlayerbotMgr.GetCreatureDataByEntry(19254);
                    if (quest && creatureData)
                    {
                        auto creatureBounds =
                            bot->GetMap()->GetCreatureBySpawnIdStore().equal_range(creatureData->spawnId);
                        if (creatureBounds.first != creatureBounds.second)
                            bot->AddQuest(quest, creatureBounds.first->second);
                    }
                }
            }

            return MoveTo(0, -11815.1f, -3190.39f, -30.7338f, false, true);
        }

        return MoveTo(0, -11906.9f, -3208.53f, -14.8616f, false, true);
    }

    return false;
}

bool MoveToDarkPortalAction::isUseful() { return bot->GetLevel() > 54; }

bool DarkPortalAzerothAction::Execute(Event /*event*/)
{
    if (bot->GetLevel() > 57)
    {
        WorldPacket packet(CMSG_AREATRIGGER);
        packet << 4354;

        return GET_PLAYERBOT_AI(bot)->DoSpecificAction("reach area trigger", Event("travel action", packet));
    }

    return false;
}

bool DarkPortalAzerothAction::isUseful() { return bot->GetLevel() > 57; }

bool MoveFromDarkPortalAction::Execute(Event /*event*/)
{
    RESET_AI_VALUE(GuidPosition, "rpg target");

    if (bot->GetTeamId() == TEAM_ALLIANCE)
        return MoveTo(530, -319.261f, 1027.213, 54.172638f, false, true);

    return MoveTo(530, -180.444f, 1027.947, 54.181538f, false, true);
}
