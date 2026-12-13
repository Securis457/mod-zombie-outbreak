/*
 * Zombie Outbreak event, phase 4: NPC infection and AI, the trigger scheduler,
 * keeping the event across restarts, removing old cures, and the status feed
 * for the client addon.
 */

#include "Bag.h"
#include "CellImpl.h"
#include "Chat.h"
#include "Containers.h"
#include "Creature.h"
#include "DatabaseEnv.h"
#include "GameTime.h"
#include "GridNotifiers.h"
#include "GridNotifiersImpl.h"
#include "Log.h"
#include "MotionMaster.h"
#include "MoveSpline.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "QuestDef.h"
#include "Random.h"
#include "RandomPlayerbotMgr.h"
#include "StringFormat.h"
#include "WorldPacket.h"
#include "WorldSession.h"
#include "WorldSessionMgr.h"
#include "WorldState.h"
#include "ZombieOutbreak.h"
#include <algorithm>
#include <list>
#include <shared_mutex>

namespace
{
    // World states that keep the event across restarts (30500/30501 are the quest and shop).
    constexpr uint32 WS_LAST_END = 30502;      // unix time the last spreading phase ended
    constexpr uint32 WS_ZONE = 30503;          // zone of the running outbreak
    constexpr uint32 WS_ENDS_AT = 30504;       // unix time the spreading phase ends (0 = not running)
    constexpr uint32 WS_STAMP = 30505;         // event stamp (quest immunity is tied to it)

    constexpr uint32 NPC_TICK_MS = 1000;
    constexpr float NPC_BITE_REACH = 4.0f;
    constexpr char const* ADDON_PREFIX = "ZOMBIEOB";

    // NPC services that must keep working: never infect these.
    constexpr uint32 SERVICE_NPC_FLAGS = UNIT_NPC_FLAG_QUESTGIVER | UNIT_NPC_FLAG_TRAINER |
        UNIT_NPC_FLAG_TRAINER_CLASS | UNIT_NPC_FLAG_TRAINER_PROFESSION | UNIT_NPC_FLAG_VENDOR_MASK |
        UNIT_NPC_FLAG_REPAIR | UNIT_NPC_FLAG_FLIGHTMASTER | UNIT_NPC_FLAG_SPIRITHEALER |
        UNIT_NPC_FLAG_SPIRITGUIDE | UNIT_NPC_FLAG_INNKEEPER | UNIT_NPC_FLAG_BANKER |
        UNIT_NPC_FLAG_PETITIONER | UNIT_NPC_FLAG_TABARDDESIGNER | UNIT_NPC_FLAG_BATTLEMASTER |
        UNIT_NPC_FLAG_AUCTIONEER | UNIT_NPC_FLAG_STABLEMASTER | UNIT_NPC_FLAG_GUILD_BANKER;

    // Per-creature state, kept on the creature (only touched on its map's thread).
    class OutbreakNpcData : public DataMap::Base
    {
    public:
        bool infected = false;
        uint32 generation = 0;
        uint32 tick = 0;
        uint32 spreadTimer = 0;
        uint32 aiTimer = 0;
        uint32 biteCooldown = 0;
        uint32 groanTimer = 0;
        bool moved = false;
    };

    OutbreakNpcData* NpcData(Creature* creature)
    {
        return creature->CustomData.GetDefault<OutbreakNpcData>("ZombieOutbreak");
    }

    bool IsBot(Player* player)
    {
        return sRandomPlayerbotMgr.IsRandomBot(player);
    }

    std::string FormatTimeLeft(int64 seconds)
    {
        int64 const days = seconds / DAY;
        int64 const hours = (seconds % DAY) / HOUR;
        int64 const minutes = (seconds % HOUR) / MINUTE;
        if (days)
            return Acore::StringFormat("{}d {}h", days, hours);

        return Acore::StringFormat("{}h {}m", hours, minutes);
    }
}

// ---------------------------------------------------------------------------
// Event state: bots, quest, persistence
// ---------------------------------------------------------------------------

void OutbreakMgr::SetEventActive(bool spreading)
{
    SetQuestAvailable(spreading && _config.cureQuestEnable);
    sRandomPlayerbotMgr.SetKeepBotsOnline(spreading && _config.botsKeepOnline);
    if (!spreading)
        sRandomPlayerbotMgr.ClearForcedActiveZones();
    SaveEventState();
    _statusTimer = _config.addonIntervalSec * IN_MILLISECONDS; // send the change right away
}

void OutbreakMgr::SaveEventState()
{
    bool const spreading = GetPhase() == OutbreakPhase::Spreading;
    sWorldState->setWorldState(WS_ZONE, spreading ? GetZone() : 0);
    sWorldState->setWorldState(WS_ENDS_AT, spreading ? uint64(_spreadEndsAt.load()) : 0);
    sWorldState->setWorldState(WS_STAMP, spreading ? _eventStamp.load() : 0);
}

// A restart in the middle of a 7-day outbreak picks it up again.
void OutbreakMgr::RestoreEventState()
{
    int64 const endsAt = int64(sWorldState->getWorldState(WS_ENDS_AT));
    uint32 const zoneId = uint32(sWorldState->getWorldState(WS_ZONE));
    if (!endsAt || !zoneId)
        return;

    if (endsAt <= GameTime::GetGameTime().count())
    {
        // It ran out while the server was down.
        sWorldState->setWorldState(WS_LAST_END, uint64(endsAt));
        sWorldState->setWorldState(WS_ENDS_AT, 0);
        SetCureForSale(true);
        if (GetPhase() == OutbreakPhase::Idle && !LoadSavedInfected().empty())
            _phase = OutbreakPhase::Aftermath;

        return;
    }

    _zoneId = zoneId;
    _spreadEndsAt = endsAt;
    _eventStamp = uint32(sWorldState->getWorldState(WS_STAMP));
    _phase = OutbreakPhase::Spreading;
    SetCureForSale(false);
    SetEventActive(true);
    LOG_INFO("module", "ZombieOutbreak: resumed the outbreak in {} ({} left).",
        ZoneName(zoneId), FormatTimeLeft(endsAt - GameTime::GetGameTime().count()));
}

// A new outbreak needs a new cure: take every Apothecary's Cure off everyone.
void OutbreakMgr::RemoveAllCures()
{
    uint32 const item = _config.cureItem;
    if (!item)
        return;

    uint32 removed = 0;
    for (Player* player : PlayersInWorld())
    {
        uint32 const count = player->GetItemCount(item, true);
        if (!count)
            continue;

        player->DestroyItemCount(item, count, true); // bags and backpack

        // DestroyItemCount skips the bank.
        for (uint8 slot = BANK_SLOT_ITEM_START; slot < BANK_SLOT_ITEM_END; ++slot)
            if (Item* it = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot); it && it->GetEntry() == item)
                player->DestroyItem(INVENTORY_SLOT_BAG_0, slot, true);

        for (uint8 bagSlot = BANK_SLOT_BAG_START; bagSlot < BANK_SLOT_BAG_END; ++bagSlot)
            if (Bag* bag = player->GetBagByPos(bagSlot))
                for (uint32 slot = 0; slot < bag->GetBagSize(); ++slot)
                    if (Item* it = bag->GetItemByPos(uint8(slot)); it && it->GetEntry() == item)
                        player->DestroyItem(bagSlot, uint8(slot), true);

        ChatHandler(player->GetSession()).SendSysMessage(
            "Your old Apothecary's Cure no longer works against this new strain.");
        removed += count;
    }

    // Offline characters. The cure is soulbound, so it can only be in their bags or bank.
    CharacterDatabaseTransaction trans = CharacterDatabase.BeginTransaction();
    trans->Append("DELETE ci FROM `character_inventory` ci JOIN `item_instance` ii ON ii.`guid` = ci.`item` "
        "JOIN `characters` c ON c.`guid` = ii.`owner_guid` WHERE ii.`itemEntry` = {} AND c.`online` = 0", item);
    trans->Append("DELETE ii FROM `item_instance` ii JOIN `characters` c ON c.`guid` = ii.`owner_guid` "
        "WHERE ii.`itemEntry` = {} AND c.`online` = 0", item);
    CharacterDatabase.CommitTransaction(trans);

    LOG_INFO("module", "ZombieOutbreak: removed {} cures from online players; offline ones are being deleted.",
        removed);
}

// ---------------------------------------------------------------------------
// Trigger scheduler
// ---------------------------------------------------------------------------

void OutbreakMgr::CheckSchedule(uint32 diff)
{
    if (!_config.enable || !_config.scheduleEnable || GetPhase() == OutbreakPhase::Spreading)
        return;

    _scheduleTimer += diff;
    if (_scheduleTimer < _config.scheduleCheckMinutes * MINUTE * IN_MILLISECONDS)
        return;

    std::string const result = RunScheduleCheck();
    Debug("schedule check: " + result);
}

OutbreakMgr::ScheduleInfo OutbreakMgr::GetScheduleInfo()
{
    ScheduleInfo info;
    uint32 const intervalMs = _config.scheduleCheckMinutes * MINUTE * IN_MILLISECONDS;
    info.nextCheckSec = _scheduleTimer < intervalMs ? (intervalMs - _scheduleTimer) / IN_MILLISECONDS : 0;

    int64 const lastEnd = int64(sWorldState->getWorldState(WS_LAST_END));
    if (lastEnd)
        info.sinceLastEndSec = std::max<int64>(0, GameTime::GetGameTime().count() - lastEnd);

    for (auto const& [accountId, session] : sWorldSessionMgr->GetAllSessions())
        if (Player* player = session ? session->GetPlayer() : nullptr)
            if (player->IsInWorld() && !IsBot(player) && !player->IsGameMaster())
                ++info.realPlayers;

    if (!_config.enable)
        info.blocker = "the module is disabled";
    else if (!_config.scheduleEnable)
        info.blocker = "Schedule.Enable is 0";
    else if (GetPhase() == OutbreakPhase::Spreading)
        info.blocker = "an outbreak is already spreading";
    else if (info.sinceLastEndSec >= 0 && info.sinceLastEndSec < int64(_config.scheduleMinDaysBetween) * DAY)
        info.blocker = Acore::StringFormat("the last outbreak ended less than {} days ago (wait {})",
            _config.scheduleMinDaysBetween,
            FormatTimeLeft(int64(_config.scheduleMinDaysBetween) * DAY - info.sinceLastEndSec));
    else if (info.realPlayers < _config.scheduleMinRealPlayers)
        info.blocker = Acore::StringFormat("{} real player(s) online, {} needed", info.realPlayers,
            _config.scheduleMinRealPlayers);

    return info;
}

std::string OutbreakMgr::RunScheduleCheck()
{
    _scheduleTimer = 0;

    ScheduleInfo const info = GetScheduleInfo();
    if (!info.blocker.empty())
        return "no outbreak: " + info.blocker;

    if (!roll_chance_i(_config.scheduleChance))
        return Acore::StringFormat("no outbreak: the {}% roll failed", _config.scheduleChance);

    std::string error;
    if (!Start(0, error))
    {
        LOG_ERROR("module", "ZombieOutbreak: scheduled start failed: {}", error);
        return "start failed: " + error;
    }

    LOG_INFO("module", "ZombieOutbreak: scheduled outbreak started in {}.", ZoneName(GetZone()));
    return "outbreak started in " + ZoneName(GetZone());
}

// ---------------------------------------------------------------------------
// Status: snapshot, player command and addon feed
// ---------------------------------------------------------------------------

// Every player in the world, bots included: bot sessions aren't in sWorldSessionMgr's list.
// Copied out so callers can do anything with them without holding the lock.
std::vector<Player*> OutbreakMgr::PlayersInWorld()
{
    std::vector<Player*> players;
    std::shared_lock<std::shared_mutex> lock(*HashMapHolder<Player>::GetLock());
    players.reserve(ObjectAccessor::GetPlayers().size());
    for (auto const& [guid, player] : ObjectAccessor::GetPlayers())
        if (player && player->IsInWorld())
            players.push_back(player);

    return players;
}

void OutbreakMgr::RebuildSnapshot()
{
    Snapshot snap;
    snap.totalNpcs = _totalNpcs;
    snap.infectedNpcs = _infectedNpcCount.load();

    for (Player* player : PlayersInWorld())
    {
        if (player->IsGameMaster())
            continue;

        ++snap.totalOnline;
        if (IsInfected(player))
        {
            ++snap.infectedOnline;
            ++snap.infectedByZone[player->GetZoneId()];
        }
    }

    {
        std::lock_guard<std::mutex> guard(_lock);
        for (auto const& [guid, zoneId] : _infectedNpcs)
            ++snap.infectedByZone[zoneId];

        _snapshot = snap;
    }
}

OutbreakMgr::Snapshot OutbreakMgr::GetSnapshot()
{
    std::lock_guard<std::mutex> guard(_lock);
    return _snapshot;
}

// Addon message, prefix ZOMBIEOB. Fields (tab-free, separated by |):
// phase | outbreak zone | seconds left | infected online | total online |
// infected NPCs | total NPCs | infected in your zone | you infected | you immune
void OutbreakMgr::SendStatus(Player* player)
{
    if (!_config.addonEnable || !player || !player->GetSession() || IsBot(player))
        return;

    Snapshot const snap = GetSnapshot();
    auto const zoneItr = snap.infectedByZone.find(player->GetZoneId());
    uint32 const inZone = zoneItr != snap.infectedByZone.end() ? zoneItr->second : 0;

    std::string const body = Acore::StringFormat("{}|{}|{}|{}|{}|{}|{}|{}|{}|{}",
        uint32(GetPhase()), GetZone() ? ZoneName(GetZone()) : "", GetSecondsLeft(),
        snap.infectedOnline, snap.totalOnline, snap.infectedNpcs, snap.totalNpcs, inZone,
        IsInfected(player) ? 1 : 0, IsImmune(player) ? 1 : 0);

    WorldPacket data;
    ChatHandler::BuildChatPacket(data, CHAT_MSG_WHISPER, LANG_ADDON, player, player,
        std::string(ADDON_PREFIX) + "\t" + body);
    player->SendDirectMessage(&data);
}

void OutbreakMgr::BroadcastStatus()
{
    for (auto const& [accountId, session] : sWorldSessionMgr->GetAllSessions())
        if (Player* player = session ? session->GetPlayer() : nullptr)
            if (player->IsInWorld())
                SendStatus(player);
}

// ---------------------------------------------------------------------------
// NPCs
// ---------------------------------------------------------------------------

void OutbreakMgr::CountEligibleNpcs()
{
    std::string types;
    for (uint32 type : _config.npcTypes)
        types += (types.empty() ? "" : ",") + std::to_string(type);

    if (types.empty())
    {
        _totalNpcs = 0;
        return;
    }

    // Roughly the same rules as IsEligibleNpc, on the open-world spawn table.
    std::string query = Acore::StringFormat(
        "SELECT COUNT(*) FROM `creature` c JOIN `creature_template` ct ON ct.`entry` = c.`id` "
        "WHERE c.`map` IN (0, 1, 530, 571) AND ct.`type` IN ({}) AND ct.`rank` <> 3 AND ct.`entry` <> {} "
        "AND (ct.`flags_extra` & {}) = 0", types, _config.apothecaryEntry,
        uint32(CREATURE_FLAG_EXTRA_TRIGGER) | (_config.npcExcludeGuards ? uint32(CREATURE_FLAG_EXTRA_GUARD) : 0));
    if (_config.npcExcludeService)
        query += Acore::StringFormat(" AND (ct.`npcflag` & {}) = 0", SERVICE_NPC_FLAGS);

    if (QueryResult result = WorldDatabase.Query(query))
        _totalNpcs = result->Fetch()[0].Get<uint32>();
}

bool OutbreakMgr::IsEligibleNpc(Creature* creature)
{
    if (!_config.npcEnable || !creature->IsAlive() || !creature->IsInWorld())
        return false;

    if (creature->GetEntry() == _config.apothecaryEntry)
        return false; // he is the one who is immune

    if (creature->IsPet() || creature->IsTotem() || creature->IsGuardian() || creature->IsSummon() ||
        creature->IsCritter() || creature->IsTrigger() || creature->GetVehicleKit() ||
        creature->IsDungeonBoss() || creature->isWorldBoss())
        return false;

    Map* map = creature->GetMap();
    if (!map || map->Instanceable())
        return false; // open world only

    if (_config.npcExcludeGuards && creature->IsGuard())
        return false;

    if (_config.npcExcludeService && creature->HasNpcFlag(NPCFlags(SERVICE_NPC_FLAGS)))
        return false;

    if (creature->HasUnitFlag(UNIT_FLAG_NOT_SELECTABLE))
        return false;

    uint32 const type = creature->GetCreatureType();
    if (std::find(_config.npcTypes.begin(), _config.npcTypes.end(), type) == _config.npcTypes.end())
        return false;

    if (_config.testLocalOnly && creature->GetZoneId() != GetZone())
        return false;

    return true;
}

bool OutbreakMgr::IsInfectedNpc(Creature* creature)
{
    if (!_infectedNpcCount.load())
        return false;

    OutbreakNpcData* data = creature->CustomData.Get<OutbreakNpcData>("ZombieOutbreak");
    return data && data->infected;
}

bool OutbreakMgr::InfectNpc(Creature* creature)
{
    if (GetPhase() != OutbreakPhase::Spreading || IsInfectedNpc(creature) || !IsEligibleNpc(creature))
        return false;

    uint32 const zoneId = creature->GetZoneId();
    bool firstInZone = false;
    {
        std::lock_guard<std::mutex> guard(_lock);
        if (_config.maxInfectedNpcs && _infectedNpcs.size() >= _config.maxInfectedNpcs)
            return false;

        if (_config.maxInfectedNpcsPerZone)
        {
            uint32 inZone = 0;
            for (auto const& [guid, zone] : _infectedNpcs)
                if (zone == zoneId && ++inZone >= _config.maxInfectedNpcsPerZone)
                    return false;
        }

        _infectedNpcs[creature->GetGUID()] = zoneId;
        firstInZone = _announcedZones.insert(zoneId).second;
    }

    ++_infectedNpcCount;

    OutbreakNpcData* data = NpcData(creature);
    data->infected = true;
    data->generation = _npcGeneration.load();
    data->tick = 0;
    data->spreadTimer = urand(0, _config.proximityIntervalMs);
    data->aiTimer = urand(0, _config.npcAiIntervalMs);
    data->biteCooldown = 0;
    data->groanTimer = urand(_config.groanMinSec, _config.groanMaxSec) * IN_MILLISECONDS;
    data->moved = false;

    if (_config.debuffSpell)
        creature->AddAura(_config.debuffSpell, creature);

    for (uint32 spellId : _config.auras)
        creature->AddAura(spellId, creature);

    Debug(Acore::StringFormat("infected NPC {} ({}) in {}", creature->GetName(), creature->GetEntry(),
        ZoneName(zoneId)));

    if (firstInZone && _config.announceSpread)
        Announce(Acore::StringFormat("The infection has spread to {}!", ZoneName(zoneId)));

    return true;
}

void OutbreakMgr::CureNpc(Creature* creature)
{
    OutbreakNpcData* data = creature->CustomData.Get<OutbreakNpcData>("ZombieOutbreak");
    if (!data || !data->infected)
        return;

    data->infected = false;
    {
        std::lock_guard<std::mutex> guard(_lock);
        if (_infectedNpcs.erase(creature->GetGUID()) && _infectedNpcCount.load())
            --_infectedNpcCount;
    }

    if (_config.debuffSpell)
        creature->RemoveAurasDueToSpell(_config.debuffSpell);

    for (uint32 spellId : _config.auras)
        creature->RemoveAurasDueToSpell(spellId);

    // Send it home if we walked it around; otherwise leave its normal movement alone.
    if (data->moved && creature->IsAlive() && !creature->IsInCombat())
    {
        creature->SetWalk(false);
        creature->GetMotionMaster()->MoveTargetedHome();
    }

    data->moved = false;
}

// Leaving the world (despawn, grid unload): just forget it, don't touch auras or movement.
void OutbreakMgr::OnCreatureRemove(Creature* creature)
{
    OutbreakNpcData* data = creature->CustomData.Get<OutbreakNpcData>("ZombieOutbreak");
    if (!data || !data->infected)
        return;

    data->infected = false;
    data->moved = false;
    std::lock_guard<std::mutex> guard(_lock);
    if (_infectedNpcs.erase(creature->GetGUID()) && _infectedNpcCount.load())
        --_infectedNpcCount;
}

void OutbreakMgr::OnCreatureKilled(Player* killer, Creature* killed)
{
    if (!IsInfectedNpc(killed))
        return;

    CureNpc(killed);

    // Infected Samples for the cure quest (off by default: players and bots drop them).
    if (killer && _config.sampleFromNpcs && _config.sampleItem &&
        killer->GetQuestStatus(_config.cureQuestId) == QUEST_STATUS_INCOMPLETE && roll_chance_i(_config.sampleChance))
        killer->AddItem(_config.sampleItem, 1);
}

// Infected NPCs near this unit catch it (players and bots only catch it from bites).
void OutbreakMgr::SpreadFrom(Unit* source)
{
    if (!_config.proximityEnable || !_config.npcEnable || GetPhase() != OutbreakPhase::Spreading)
        return;

    std::list<Creature*> nearby;
    Acore::AnyUnitInObjectRangeCheck check(source, _config.proximityRadius);
    Acore::CreatureListSearcher<Acore::AnyUnitInObjectRangeCheck> searcher(source, nearby, check);
    Cell::VisitObjects(source, searcher, _config.proximityRadius);

    for (Creature* creature : nearby)
        if (creature != source && roll_chance_i(_config.proximityChance))
            InfectNpc(creature);
}

void OutbreakMgr::OnCreatureUpdate(Creature* creature, uint32 diff)
{
    if (!_infectedNpcCount.load())
        return;

    OutbreakNpcData* data = creature->CustomData.Get<OutbreakNpcData>("ZombieOutbreak");
    if (!data || !data->infected)
        return;

    // The spreading phase ended (or a GM stopped it): cure ourselves.
    if (GetPhase() != OutbreakPhase::Spreading || data->generation != _npcGeneration.load() || !creature->IsAlive())
    {
        CureNpc(creature);
        return;
    }

    data->tick += diff;
    if (data->tick < NPC_TICK_MS)
        return;

    uint32 const elapsed = data->tick;
    data->tick = 0;

    // Evading strips auras; put the look back.
    if (_config.debuffSpell && !creature->HasAura(_config.debuffSpell))
    {
        creature->AddAura(_config.debuffSpell, creature);
        for (uint32 spellId : _config.auras)
            creature->AddAura(spellId, creature);
    }

    data->biteCooldown = data->biteCooldown > elapsed ? data->biteCooldown - elapsed : 0;

    if (data->spreadTimer <= elapsed)
    {
        data->spreadTimer = _config.proximityIntervalMs;
        SpreadFrom(creature);
    }
    else
        data->spreadTimer -= elapsed;

    if (_config.groansEnable)
    {
        if (data->groanTimer <= elapsed)
        {
            data->groanTimer = urand(_config.groanMinSec, _config.groanMaxSec) * IN_MILLISECONDS;
            if (!_config.groanSounds.empty())
                Groan(creature, Acore::Containers::SelectRandomContainerElement(_config.groanSounds));

            if (_config.chatEnable && !_config.botLines.empty() &&
                creature->GetCreatureType() == CREATURE_TYPE_HUMANOID && roll_chance_i(_config.npcChatChance))
                creature->Say(Acore::Containers::SelectRandomContainerElement(_config.botLines), LANG_UNIVERSAL);
        }
        else
            data->groanTimer -= elapsed;
    }

    if (data->aiTimer <= elapsed)
    {
        data->aiTimer = _config.npcAiIntervalMs;
        RunNpcAi(creature);
    }
    else
        data->aiTimer -= elapsed;
}

// Out of combat, infected NPCs shamble towards the nearest uninfected unit and bite it.
void OutbreakMgr::RunNpcAi(Creature* creature)
{
    if (creature->IsInCombat() || creature->IsInEvadeMode() || creature->HasUnitState(UNIT_STATE_CASTING) ||
        creature->HasUnitState(UNIT_STATE_ROOT | UNIT_STATE_STUNNED))
        return;

    OutbreakNpcData* data = NpcData(creature);
    Unit* target = FindBiteTarget(creature, _config.npcSeekRadius);
    if (!target)
    {
        // Nothing to bite: shamble to a random spot nearby once the last walk is done.
        // Infected NPCs that all walked to the same victim spread out again this way.
        if (_config.npcWanderRadius <= 0.0f || !creature->movespline->Finalized())
            return;

        // Drifted far from its spawn chasing victims: wander back that way.
        Position const& home = creature->GetHomePosition();
        float const leash = std::max(_config.npcWanderRadius * 4.0f, _config.npcSeekRadius);
        creature->SetWalk(true);
        if (creature->GetExactDist2d(home) > leash)
        {
            float x, y, z;
            creature->GetRandomPoint(home, _config.npcWanderRadius, x, y, z);
            creature->GetMotionMaster()->MovePoint(0, x, y, z);
        }
        else
            creature->GetMotionMaster()->MovePoint(0, creature->GetRandomNearPosition(
                frand(_config.npcWanderRadius / 3.0f, _config.npcWanderRadius)));

        data->moved = true;
        return;
    }

    if (creature->GetDistance(target) <= NPC_BITE_REACH)
    {
        if (data->biteCooldown)
            return;

        data->biteCooldown = _config.npcBiteCooldownMs;
        creature->SetFacingToObject(target);
        if (_config.biteEnable)
        {
            creature->CastSpell(target, _config.biteEffectSpell, true); // the bite hook does the infecting
            if (!creature->IsValidAttackTarget(target))
                Bite(creature, target); // hostile spells can't hit friendly targets
        }
        else
            Bite(creature, target);

        return;
    }

    // Shamble over, to a random side of the target so a pack doesn't pile up on one spot.
    float x, y, z;
    float const angle = target->GetAngle(creature) + frand(-float(M_PI) / 2.0f, float(M_PI) / 2.0f);
    target->GetNearPoint(creature, x, y, z, creature->GetCombatReach(), 2.0f, angle);
    creature->SetWalk(true);
    creature->GetMotionMaster()->MovePoint(0, x, y, z);
    data->moved = true;
}
