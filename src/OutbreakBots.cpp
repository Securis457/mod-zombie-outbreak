/*
 * Zombie Outbreak event, phase 5: random bots.
 *
 *  - Infected bots (while spreading) stop their normal routine and hunt: walk to
 *    the nearest uninfected player, bot or NPC, leap and bite, feast when hurt.
 *    Bots grouped with a real player keep following them and only bite what is
 *    in reach.
 *  - The cure economy, once the cure is on sale:
 *      seekers  (some bots in affected zones, and every bot that gets cured)
 *               hearth to Apothecary Grimsby, buy the cure, come back;
 *      curers   (bots holding the cure) throw it at infected bots first, and now
 *               and then announce themselves and go after an infected real player.
 *      the infected (once the cure is on sale) each go and get cured within
 *               Bots.SelfCureMin/MaxMinutes: the same trip, then they drink it;
 *               offline infected bots are cured in the database over the same time.
 *  - Bots in outbreak zones are kept fully active (local mod-playerbots patch).
 */

#include "CellImpl.h"
#include "Chat.h"
#include "Containers.h"
#include "Creature.h"
#include "DatabaseEnv.h"
#include "GridNotifiers.h"
#include "GridNotifiersImpl.h"
#include "Group.h"
#include "Log.h"
#include "Map.h"
#include "MotionMaster.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "Playerbots.h"
#include "Random.h"
#include "RandomPlayerbotMgr.h"
#include "StringFormat.h"
#include "WorldSession.h"
#include "WorldSessionMgr.h"
#include "ZombieOutbreak.h"
#include <list>

namespace
{
    enum class BotRole : uint8
    {
        None,
        Seeker,     // going to buy the cure
        Curer       // has the cure, curing the infected
    };

    enum SeekerStage : uint8
    {
        SEEK_START,
        SEEK_HEARTHING,     // "casting" the hearth, about to leave
        SEEK_SHOPPING,      // at Grimsby
        SEEK_RETURNING
    };

    constexpr uint32 HEARTH_MS = 10 * IN_MILLISECONDS;
    constexpr uint32 SHOPPING_MS = 8 * IN_MILLISECONDS;
    constexpr uint32 BACK_MS = 3 * IN_MILLISECONDS;
    constexpr uint32 THROW_COOLDOWN_MS = 5 * IN_MILLISECONDS;

    // Strategies that move a bot around on its own; removed while we steer it.
    constexpr char const* PAUSE_STRATEGIES = "-grind,-new rpg,-rpg,-move random,-travel,-quest,-follow,"
        "-start duel,-duel,-lfg,-bg,-gather,-loot,-mount,-pvp";

    class OutbreakBotData : public DataMap::Base
    {
    public:
        BotRole role = BotRole::None;
        uint8 stage = SEEK_START;
        uint32 aiTimer = 0;
        uint32 stageTimer = 0;
        uint32 idleMs = 0;
        uint32 throwCooldown = 0;
        bool paused = false;
        ObjectGuid chasing;         // real player we announced we'd cure
        bool wasCured = false;      // was infected and got cured: gets the cure without the trip
        bool selfCureArmed = false; // infected, cure on sale: selfCureMs counts down to its own cure
        uint32 selfCureMs = 0;
        WorldLocation returnTo;     // where a seeker goes back to
    };

    OutbreakBotData* BotData(Player* bot)
    {
        return bot->CustomData.GetDefault<OutbreakBotData>("ZombieOutbreakBot");
    }

    // A cured bot takes up the cure on the spot, no trip to the Apothecary.
    void GiveBotCure(Player* bot, OutbreakBotData* data)
    {
        uint32 const cureItem = sOutbreakMgr->Config().cureItem;
        if (cureItem && !bot->HasItemCount(cureItem, 1))
            bot->AddItem(cureItem, 1);

        data->stage = SEEK_START;
        data->role = BotRole::Curer;
        data->idleMs = 0;
        sOutbreakMgr->Debug(Acore::StringFormat("{} was cured and takes up the cure", bot->GetName()));
    }

    bool IsHumanPlayer(Player* player)
    {
        return player && !GET_PLAYERBOT_AI(player);
    }

    bool InGroupWithRealPlayer(Player* bot)
    {
        Group* group = bot->GetGroup();
        if (!group)
            return false;

        for (GroupReference* ref = group->GetFirstMember(); ref; ref = ref->next())
            if (Player* member = ref->GetSource(); member && member != bot && IsHumanPlayer(member))
                return true;

        return false;
    }

    // Stop the bot's own routine so it goes where we send it.
    void Pause(Player* bot, OutbreakBotData* data)
    {
        if (data->paused)
            return;

        if (PlayerbotAI* botAI = GET_PLAYERBOT_AI(bot))
            botAI->ChangeStrategy(PAUSE_STRATEGIES, BOT_STATE_NON_COMBAT);

        if (bot->IsMounted())
            bot->Dismount();

        data->paused = true;
    }

    void Resume(Player* bot, OutbreakBotData* data)
    {
        if (!data->paused)
            return;

        if (PlayerbotAI* botAI = GET_PLAYERBOT_AI(bot))
            botAI->ResetStrategies();

        data->paused = false;
    }

    void WalkTowards(Player* bot, Unit* target)
    {
        float x, y, z;
        target->GetNearPoint(bot, x, y, z, bot->GetCombatReach(), 2.0f, target->GetAngle(bot));
        bot->GetMotionMaster()->MovePoint(0, x, y, z);
    }
}

void OutbreakMgr::LoadApothecaryLocations()
{
    if (QueryResult result = WorldDatabase.Query(
        "SELECT `map`, `position_x`, `position_y`, `position_z`, `orientation` FROM `creature` WHERE `id` = {}",
        _config.apothecaryEntry))
    {
        do
        {
            Field* fields = result->Fetch();
            WorldLocation const location(fields[0].Get<uint16>(), fields[1].Get<float>(), fields[2].Get<float>(),
                fields[3].Get<float>(), fields[4].Get<float>());
            if (location.GetMapId() == 0)
                _apothecaryAlliance = location;   // Stormwind
            else if (location.GetMapId() == 1)
                _apothecaryHorde = location;      // Orgrimmar
        } while (result->NextRow());
    }
}

// Nearest uninfected player, bot or NPC that could be bitten.
Unit* OutbreakMgr::FindBiteTarget(Unit* hunter, float radius)
{
    std::list<Unit*> nearby;
    Acore::AnyUnitInObjectRangeCheck check(hunter, radius);
    Acore::UnitListSearcher<Acore::AnyUnitInObjectRangeCheck> searcher(hunter, nearby, check);
    Cell::VisitObjects(hunter, searcher, radius);

    Unit* best = nullptr;
    float bestDistance = 0.0f;
    for (Unit* unit : nearby)
    {
        if (unit == hunter)
            continue;

        if (Player* player = unit->ToPlayer())
        {
            if (player->IsGameMaster() || IsInfected(player) || IsImmune(player) || !player->IsVisible())
                continue;
        }
        else if (Creature* creature = unit->ToCreature())
        {
            if (IsInfectedNpc(creature) || !IsEligibleNpc(creature))
                continue;
        }
        else
            continue;

        float const distance = hunter->GetDistance(unit);
        if (!best || distance < bestDistance)
        {
            best = unit;
            bestDistance = distance;
        }
    }

    return best;
}

void OutbreakMgr::OnBotInfected(Player* bot)
{
    OutbreakBotData* data = BotData(bot);
    data->role = BotRole::None;   // zombies don't cure
    data->chasing.Clear();
    data->selfCureArmed = false;
}

// Every cured bot goes and buys the cure, to cure others.
void OutbreakMgr::OnBotCured(Player* bot)
{
    if (!_config.botsEnable)
        return;

    OutbreakBotData* data = BotData(bot);
    data->wasCured = true;
    data->selfCureArmed = false;
    if (data->role == BotRole::None)
    {
        data->role = BotRole::Seeker;
        data->stage = SEEK_START;
    }

    // Once the cure is discovered, a cured bot walks away with one and starts curing at once.
    if (_config.botCuredGetCure && _cureForSale.load())
        GiveBotCure(bot, data);
}

// The cure just went on sale: some of the bots near the infection go and get it.
void OutbreakMgr::PickSeekers()
{
    if (!_config.botsEnable || !_config.botSeekerPercent)
        return;

    Snapshot const snap = GetSnapshot();
    uint32 picked = 0;
    for (Player* bot : PlayersInWorld())
    {
        if (!sRandomPlayerbotMgr.IsRandomBot(bot) || IsInfected(bot))
            continue;

        uint32 const zoneId = bot->GetZoneId();
        if (zoneId != GetZone() && !snap.infectedByZone.count(zoneId))
            continue;

        OutbreakBotData* data = BotData(bot);
        if (data->role != BotRole::None || !roll_chance_i(_config.botSeekerPercent))
            continue;

        data->role = BotRole::Seeker;
        data->stage = SEEK_START;
        ++picked;
    }

    LOG_INFO("module", "ZombieOutbreak: {} bots set off to buy the cure.", picked);
}

// Everyone is clean (or a GM stopped it): give every bot its normal routine back.
void OutbreakMgr::ResetAllBots()
{
    for (Player* bot : PlayersInWorld())
    {
        if (!sRandomPlayerbotMgr.IsRandomBot(bot))
            continue;

        OutbreakBotData* data = bot->CustomData.Get<OutbreakBotData>("ZombieOutbreakBot");
        if (!data)
            continue;

        data->role = BotRole::None;
        data->chasing.Clear();
        data->selfCureArmed = false;
        Resume(bot, data);
    }
}

// Keep bots fully active in the outbreak zone and wherever the infection is.
void OutbreakMgr::UpdateForcedZones()
{
    sRandomPlayerbotMgr.ClearForcedActiveZones();
    if (!_config.wakeZones || GetPhase() != OutbreakPhase::Spreading)
        return;

    sRandomPlayerbotMgr.SetZoneForcedActive(GetZone(), true);
    if (!_config.wakeZonesOnSpread)
        return;

    Snapshot const snap = GetSnapshot();
    for (auto const& [zoneId, count] : snap.infectedByZone)
        sRandomPlayerbotMgr.SetZoneForcedActive(zoneId, true);
}

void OutbreakMgr::OnBotUpdate(Player* bot, uint32 elapsed)
{
    if (!bot->IsInWorld() || bot->IsBeingTeleported() || !bot->IsAlive())
        return;

    OutbreakBotData* data = BotData(bot);
    data->throwCooldown = data->throwCooldown > elapsed ? data->throwCooldown - elapsed : 0;
    data->stageTimer = data->stageTimer > elapsed ? data->stageTimer - elapsed : 0;
    data->selfCureMs = data->selfCureMs > elapsed ? data->selfCureMs - elapsed : 0;

    data->aiTimer += elapsed;
    if (data->aiTimer < _config.botAiIntervalMs)
        return;

    data->aiTimer = 0;
    bool const groupedWithReal = _config.botsRespectGroups && InGroupWithRealPlayer(bot);

    if (IsInfected(bot))
    {
        if (GetPhase() != OutbreakPhase::Spreading && _cureForSale.load())
        {
            BotSelfCure(bot);    // aftermath: roam normally, then go and get cured
            return;
        }

        if (GetPhase() != OutbreakPhase::Spreading || !_config.botsHunt)
        {
            Resume(bot, data);   // roam normally until someone cures it
            return;
        }

        if (groupedWithReal)
        {
            // Follow the real player; only bite what is already in reach.
            Resume(bot, data);
            if (Unit* target = FindBiteTarget(bot, 5.0f))
                LeapAndBite(bot, target);
            return;
        }

        Pause(bot, data);
        BotHunt(bot);
        return;
    }

    if (groupedWithReal && data->role != BotRole::None)
    {
        data->role = BotRole::None;   // the real player's group comes first
        Resume(bot, data);
        return;
    }

    switch (data->role)
    {
        case BotRole::Seeker:
            BotSeek(bot);
            break;
        case BotRole::Curer:
            BotCure(bot);
            break;
        default:
            Resume(bot, data);
            break;
    }
}

void OutbreakMgr::BotHunt(Player* bot)
{
    if (bot->IsInCombat() || bot->HasUnitState(UNIT_STATE_CASTING))
        return; // its combat AI handles fights

    // Hurt: try to feast on a corpse first.
    if (_config.feastEnable && bot->GetHealthPct() < 50.0f && !bot->HasSpellCooldown(_config.feastSpell))
        bot->CastSpell(bot, _config.feastSpell, false);

    Unit* target = FindBiteTarget(bot, _config.botSeekRadius);
    if (!target)
    {
        // Nothing around: shamble a bit.
        if (!bot->isMoving() && roll_chance_i(25))
        {
            Position pos = bot->GetPosition();
            bot->MovePosition(pos, frand(5.0f, 15.0f), frand(0.0f, 2.0f * float(M_PI)));
            bot->GetMotionMaster()->MovePoint(0, pos);
        }
        return;
    }

    if (bot->GetDistance(target) <= _config.biteLeapRange)
        LeapAndBite(bot, target);
    else
        WalkTowards(bot, target);
}

void OutbreakMgr::BotSeek(Player* bot)
{
    OutbreakBotData* data = BotData(bot);

    // Already has one (not one it just bought: then it still has to come back).
    if (data->stage == SEEK_START && bot->HasItemCount(_config.cureItem, 1))
    {
        data->role = BotRole::Curer;
        data->idleMs = 0;
        return;
    }

    // Nothing to buy yet: carry on normally and check again later.
    if (!_cureForSale.load())
    {
        Resume(bot, data);
        return;
    }

    // Cured bots (cured while the cure was still undiscovered) skip the trip too.
    if (data->wasCured && _config.botCuredGetCure && !IsInfected(bot))
    {
        GiveBotCure(bot, data);
        return;
    }

    Pause(bot, data);
    WorldLocation const& shop = bot->GetTeamId() == TEAM_ALLIANCE ? _apothecaryAlliance : _apothecaryHorde;

    switch (data->stage)
    {
        case SEEK_START:
            data->returnTo = bot->GetWorldLocation();
            data->stage = SEEK_HEARTHING;
            data->stageTimer = HEARTH_MS;
            bot->Say("Back in a bit, I need to see the Apothecary.", LANG_UNIVERSAL);
            break;

        case SEEK_HEARTHING:
            if (data->stageTimer)
                break;

            if (shop.GetMapId() == MAPID_INVALID)
            {
                data->stage = SEEK_SHOPPING;   // no Grimsby spawned: just buy it here
                break;
            }

            bot->TeleportTo(shop.GetMapId(), shop.GetPositionX() + frand(-3.0f, 3.0f),
                shop.GetPositionY() + frand(-3.0f, 3.0f), shop.GetPositionZ(), shop.GetOrientation());
            data->stage = SEEK_SHOPPING;
            data->stageTimer = SHOPPING_MS;
            break;

        case SEEK_SHOPPING:
        {
            if (data->stageTimer)
                break;

            ItemTemplate const* proto = sObjectMgr->GetItemTemplate(_config.cureItem);
            uint32 const price = proto ? proto->BuyPrice : 0;
            if (price && bot->GetMoney() >= price)
                bot->ModifyMoney(-int32(price), false);

            bot->AddItem(_config.cureItem, 1);
            data->stage = SEEK_RETURNING;
            data->stageTimer = BACK_MS;
            break;
        }

        case SEEK_RETURNING:
            if (data->stageTimer)
                break;

            if (data->returnTo.GetMapId() != MAPID_INVALID && data->returnTo.GetMapId() != bot->GetMapId())
                bot->TeleportTo(data->returnTo);
            else if (data->returnTo.GetMapId() == bot->GetMapId() && bot->GetDistance(data->returnTo) > 50.0f)
                bot->TeleportTo(data->returnTo);

            data->stage = SEEK_START;
            data->role = BotRole::Curer;
            data->idleMs = 0;
            if (IsInfected(bot))
            {
                bot->Say("Much better. Who else needs some of this?", LANG_UNIVERSAL);
                Cure(bot);      // went for its own cure: drinks it, then cures others
            }
            break;
    }
}

// Infected bot after the cure is discovered: carry on normally until its turn comes,
// then make the trip to the Apothecary (or, if it can't leave, drink a cure on the spot).
void OutbreakMgr::BotSelfCure(Player* bot)
{
    OutbreakBotData* data = BotData(bot);
    if (!data->selfCureArmed)
    {
        data->selfCureArmed = true;
        data->selfCureMs = urand(_config.botSelfCureMinMinutes, _config.botSelfCureMaxMinutes) *
            MINUTE * IN_MILLISECONDS;
        data->role = BotRole::None;
        data->stage = SEEK_START;
        Debug(Acore::StringFormat("infected bot {} goes for the cure in {} s", bot->GetName(),
            data->selfCureMs / IN_MILLISECONDS));
    }

    if (data->role == BotRole::Seeker)
    {
        BotSeek(bot);
        return;
    }

    if (data->selfCureMs)
    {
        Resume(bot, data);
        return;
    }

    // Grouped with a real player, in a dungeon or battleground, or already holding one: no trip.
    bool const stayPut = (_config.botsRespectGroups && InGroupWithRealPlayer(bot)) ||
        bot->GetMap()->Instanceable() || bot->HasItemCount(_config.cureItem, 1);
    if (stayPut || !_config.botsEnable)
    {
        Resume(bot, data);
        bot->Say("Finally, the Apothecary's cure...", LANG_UNIVERSAL);
        Cure(bot);
        return;
    }

    data->role = BotRole::Seeker;
    data->stage = SEEK_START;
    BotSeek(bot);
}

void OutbreakMgr::BotCure(Player* bot)
{
    OutbreakBotData* data = BotData(bot);
    if (!bot->HasItemCount(_config.cureItem, 1))
    {
        data->role = BotRole::Seeker;   // lost it (a new outbreak took it away)
        data->stage = SEEK_START;
        return;
    }

    if (bot->IsInCombat())
        return;

    Pause(bot, data);

    // Infected bots nearby come first.
    Player* patient = nullptr;
    float bestDistance = 0.0f;
    std::list<Player*> nearby;
    Acore::AnyPlayerInObjectRangeCheck check(bot, _config.botSeekRadius * 2.0f);
    Acore::PlayerListSearcher<Acore::AnyPlayerInObjectRangeCheck> searcher(bot, nearby, check);
    Cell::VisitObjects(bot, searcher, _config.botSeekRadius * 2.0f);
    for (Player* other : nearby)
    {
        if (other == bot || !sRandomPlayerbotMgr.IsRandomBot(other) || !IsInfected(other))
            continue;

        float const distance = bot->GetDistance(other);
        if (!patient || distance < bestDistance)
        {
            patient = other;
            bestDistance = distance;
        }
    }

    // Otherwise, now and then, a real player: announce it, then go after them.
    if (!patient)
    {
        Player* chased = data->chasing ? ObjectAccessor::FindPlayer(data->chasing) : nullptr;
        if (chased && (!chased->IsInWorld() || chased->GetMapId() != bot->GetMapId() || !IsInfected(chased) ||
            bot->GetDistance(chased) > _config.botRealPlayerRange))
            chased = nullptr;

        if (!chased && roll_chance_i(_config.botCureRealPlayerChance))
        {
            for (auto const& ref : bot->GetMap()->GetPlayers())
            {
                Player* other = ref.GetSource();
                if (IsHumanPlayer(other) && !other->IsGameMaster() && IsInfected(other) &&
                    bot->GetDistance(other) <= _config.botRealPlayerRange)
                {
                    chased = other;
                    std::string line = _config.botAnnounceLines.empty() ?
                        std::string("Hold still, %s! I've got the Apothecary's cure!") :
                        Acore::Containers::SelectRandomContainerElement(_config.botAnnounceLines);
                    if (std::size_t pos = line.find("%s"); pos != std::string::npos)
                        line.replace(pos, 2, other->GetName());

                    bot->Yell(line, LANG_UNIVERSAL);
                    bot->Whisper(line, LANG_UNIVERSAL, other);
                    Debug(Acore::StringFormat("bot {} goes after {} with the cure", bot->GetName(), other->GetName()));
                    break;
                }
            }
        }

        data->chasing = chased ? chased->GetGUID() : ObjectGuid::Empty;
        patient = chased;
    }

    if (!patient)
    {
        data->idleMs += _config.botAiIntervalMs;
        if (data->idleMs >= _config.botCurerIdleMinutes * MINUTE * IN_MILLISECONDS)
        {
            data->role = BotRole::None;   // nobody left to cure around here
            Resume(bot, data);
        }
        return;
    }

    data->idleMs = 0;
    if (bot->GetDistance(patient) <= std::min(_config.cureThrowRange, 25.0f))
    {
        if (data->throwCooldown)
            return;

        data->throwCooldown = THROW_COOLDOWN_MS;
        bot->SetFacingToObject(patient);
        bot->CastSpell(patient, _config.cureSpell, true);   // the cure hook does the curing
        if (patient->GetGUID() == data->chasing)
            data->chasing.Clear();
    }
    else
        WalkTowards(bot, patient);
}
