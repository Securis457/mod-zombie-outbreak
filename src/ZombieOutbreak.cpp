/*
 * Zombie Outbreak event: shared state and logic (phases 1-5).
 */

#include "ZombieOutbreak.h"
#include "CellImpl.h"
#include "CharacterCache.h"
#include "Chat.h"
#include "Map.h"
#include "Config.h"
#include "Containers.h"
#include "DBCStores.h"
#include "DatabaseEnv.h"
#include "GameTime.h"
#include "GridNotifiers.h"
#include "GridNotifiersImpl.h"
#include "Log.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "PlayerSettings.h"
#include "PlayerbotAIConfig.h"
#include "Random.h"
#include "RandomPlayerbotMgr.h"
#include "Spell.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "StringConvert.h"
#include "StringFormat.h"
#include "Tokenize.h"
#include "Creature.h"
#include "World.h"
#include "WorldState.h"
#include <list>
#include "WorldSession.h"
#include "WorldSessionMgr.h"

namespace
{
    constexpr char const* SETTING_SOURCE = "mod-zombie-outbreak";
    constexpr uint32 SETTING_INFECTED = 0;
    constexpr uint32 SETTING_IMMUNE = 1;     // event stamp of the outbreak the cure quest made you immune to

    constexpr uint32 GROAN_CHECK_INTERVAL = 1000;
    constexpr float BITE_REACH = 5.0f;       // melee reach of the bite itself
    constexpr float LANDED_REACH = 8.0f;     // target may have moved while we flew

    // mod-zombie-look keeps its visuals on players who turned them on themselves.
    constexpr char const* ZOMBIE_LOOK_SOURCE = "mod-zombie-look";

    constexpr uint32 CLEAN_CHECK_INTERVAL = 60 * IN_MILLISECONDS;

    std::mutex announceLock;

    std::vector<uint32> ParseIdList(std::string const& list)
    {
        std::vector<uint32> ids;
        for (std::string_view token : Acore::Tokenize(list, ' ', false))
            if (Optional<uint32> id = Acore::StringTo<uint32>(token))
                ids.push_back(*id);

        return ids;
    }

    bool IsBot(Player* player)
    {
        return sRandomPlayerbotMgr.IsRandomBot(player);
    }

    std::vector<std::string> ParseTextList(std::string const& list)
    {
        std::vector<std::string> lines;
        for (std::string_view token : Acore::Tokenize(list, '|', false))
            lines.emplace_back(token);

        return lines;
    }

    // Per-player timers, kept on the player object.
    class OutbreakPlayerData : public DataMap::Base
    {
    public:
        uint32 groanTimer = 0;      // ms until the next groan
        uint32 sinceCheck = 0;      // ms since the last infected check
        uint32 lastBiteMs = 0;      // getMSTime() of the last bite or leap
        uint32 spreadTimer = 0;     // ms until the next proximity check
        uint32 lastSampleMs = 0;    // getMSTime() when a killer last took a sample from us
    };

    OutbreakPlayerData* GetData(Player* player)
    {
        return player->CustomData.GetDefault<OutbreakPlayerData>("ZombieOutbreak");
    }
}

OutbreakMgr* OutbreakMgr::instance()
{
    static OutbreakMgr instance;
    return &instance;
}

void OutbreakMgr::LoadConfig(bool reload)
{
    _config.enable = sConfigMgr->GetOption<bool>("ZombieOutbreak.Enable", true);
    _config.zonesRaw = sConfigMgr->GetOption<std::string>("ZombieOutbreak.Zones",
        "12 40 44 10 14 17 215 85 130 141 148 1 38");
    _config.durationMinutes = sConfigMgr->GetOption<uint32>("ZombieOutbreak.DurationMinutes", 10080);
    _config.aurasRaw = sConfigMgr->GetOption<std::string>("ZombieOutbreak.Auras", "41290 51201");
    _config.debuffSpell = sConfigMgr->GetOption<uint32>("ZombieOutbreak.DebuffSpell", 45771);
    _config.announceStart = sConfigMgr->GetOption<bool>("ZombieOutbreak.Announce.Start", true);
    _config.announcePatientZero = sConfigMgr->GetOption<bool>("ZombieOutbreak.Announce.PatientZero", true);
    _config.announcePatientZeroName = sConfigMgr->GetOption<bool>("ZombieOutbreak.Announce.PatientZeroName", false);
    _config.announceContained = sConfigMgr->GetOption<bool>("ZombieOutbreak.Announce.Contained", true);
    _config.announceAllClean = sConfigMgr->GetOption<bool>("ZombieOutbreak.Announce.AllClean", true);
    _config.announceScreenText = sConfigMgr->GetOption<bool>("ZombieOutbreak.Announce.ScreenText", true);
    _config.testLocalOnly = sConfigMgr->GetOption<bool>("ZombieOutbreak.Test.LocalOnly", false);
    _config.debug = sConfigMgr->GetOption<bool>("ZombieOutbreak.Debug", false);

    _config.biteEnable = sConfigMgr->GetOption<bool>("ZombieOutbreak.Bite.Enable", true);
    _config.biteSpell = sConfigMgr->GetOption<uint32>("ZombieOutbreak.Bite.Spell", 54932);
    _config.biteEffectSpell = sConfigMgr->GetOption<uint32>("ZombieOutbreak.Bite.EffectSpell", 43948);
    _config.biteChance = std::min<uint32>(100, sConfigMgr->GetOption<uint32>("ZombieOutbreak.Bite.Chance", 100));
    _config.biteLeap = sConfigMgr->GetOption<bool>("ZombieOutbreak.Bite.Leap", true);
    _config.biteLeapRange = sConfigMgr->GetOption<float>("ZombieOutbreak.Bite.LeapRange", 25.0f);
    _config.biteCooldownMs = sConfigMgr->GetOption<uint32>("ZombieOutbreak.Bite.CooldownSec", 3) * IN_MILLISECONDS;
    _config.feastEnable = sConfigMgr->GetOption<bool>("ZombieOutbreak.Feast.Enable", true);
    _config.feastSpell = sConfigMgr->GetOption<uint32>("ZombieOutbreak.Feast.Spell", 20577);
    _config.groansEnable = sConfigMgr->GetOption<bool>("ZombieOutbreak.Groans.Enable", true);
    _config.groanSoundsRaw = sConfigMgr->GetOption<std::string>("ZombieOutbreak.Groans.Sounds", "1472 1473 409 12940");
    _config.groanMinSec = sConfigMgr->GetOption<uint32>("ZombieOutbreak.Groans.MinSec", 40);
    _config.groanMaxSec = std::max(_config.groanMinSec,
        sConfigMgr->GetOption<uint32>("ZombieOutbreak.Groans.MaxSec", 120));
    _config.combatSound = sConfigMgr->GetOption<uint32>("ZombieOutbreak.Groans.CombatSound", 1473);
    _config.chatEnable = sConfigMgr->GetOption<bool>("ZombieOutbreak.Chat.Enable", true);
    _config.chatChance = std::min<uint32>(100, sConfigMgr->GetOption<uint32>("ZombieOutbreak.Chat.Chance", 25));
    _config.chatWords = ParseTextList(sConfigMgr->GetOption<std::string>("ZombieOutbreak.Chat.Words",
        "Braaains|Mrrrgh|Uuuurgh|Fleeesh|Hnnnngh"));
    _config.botChatChance = std::min<uint32>(100, sConfigMgr->GetOption<uint32>("ZombieOutbreak.Chat.BotChance", 30));
    _config.botLines = ParseTextList(sConfigMgr->GetOption<std::string>("ZombieOutbreak.Chat.BotLines",
        "Braaains...|Fleeesh... must... feast...|Uuurrgh...|So... hungry...|Join us..."));

    _config.cureQuestEnable = sConfigMgr->GetOption<bool>("ZombieOutbreak.Cure.QuestEnable", true);
    _config.cureQuestId = sConfigMgr->GetOption<uint32>("ZombieOutbreak.Cure.QuestId", 30500);
    _config.cureWorldState = sConfigMgr->GetOption<uint32>("ZombieOutbreak.Cure.WorldState", 30500);
    _config.cureShopWorldState = sConfigMgr->GetOption<uint32>("ZombieOutbreak.Cure.ShopWorldState", 30501);
    _config.cureQuestImmunity = sConfigMgr->GetOption<bool>("ZombieOutbreak.Cure.QuestGrantsImmunity", true);
    _config.cureSpell = sConfigMgr->GetOption<uint32>("ZombieOutbreak.Cure.Spell", 48309);
    _config.cureItem = sConfigMgr->GetOption<uint32>("ZombieOutbreak.Cure.Item", 2462);
    _config.sampleItem = sConfigMgr->GetOption<uint32>("ZombieOutbreak.Cure.SampleItem", 5438);
    _config.sampleChance = std::min<uint32>(100,
        sConfigMgr->GetOption<uint32>("ZombieOutbreak.Cure.SampleChance", 100));
    _config.sampleFromPlayers = sConfigMgr->GetOption<bool>("ZombieOutbreak.Cure.SamplesFromPlayers", true);
    _config.sampleFromNpcs = sConfigMgr->GetOption<bool>("ZombieOutbreak.Cure.SamplesFromNpcs", false);
    _config.sampleVictimCooldownSec =
        sConfigMgr->GetOption<uint32>("ZombieOutbreak.Cure.SampleVictimCooldownSec", 300);
    _config.cureThrowRange = sConfigMgr->GetOption<float>("ZombieOutbreak.Cure.ThrowRange", 30.0f);
    _config.apothecaryEntry = sConfigMgr->GetOption<uint32>("ZombieOutbreak.Cure.ApothecaryEntry", 601100);

    _config.npcEnable = sConfigMgr->GetOption<bool>("ZombieOutbreak.Npc.Enable", true);
    _config.proximityEnable = sConfigMgr->GetOption<bool>("ZombieOutbreak.Proximity.Enable", true);
    _config.proximityRadius = sConfigMgr->GetOption<float>("ZombieOutbreak.Proximity.Radius", 5.0f);
    _config.proximityChance = std::min<uint32>(100,
        sConfigMgr->GetOption<uint32>("ZombieOutbreak.Proximity.Chance", 20));
    _config.proximityIntervalMs = std::max<uint32>(500,
        sConfigMgr->GetOption<uint32>("ZombieOutbreak.Proximity.IntervalMs", 2000));
    _config.npcTypes = ParseIdList(sConfigMgr->GetOption<std::string>("ZombieOutbreak.Npc.Types", "1 7"));
    _config.npcExcludeService = sConfigMgr->GetOption<bool>("ZombieOutbreak.Npc.ExcludeServiceNpcs", false);
    _config.npcExcludeGuards = sConfigMgr->GetOption<bool>("ZombieOutbreak.Npc.ExcludeGuards", false);
    _config.npcSeekRadius = sConfigMgr->GetOption<float>("ZombieOutbreak.Npc.SeekRadius", 30.0f);
    _config.npcWanderRadius = sConfigMgr->GetOption<float>("ZombieOutbreak.Npc.WanderRadius", 12.0f);
    _config.npcAiIntervalMs = std::max<uint32>(500,
        sConfigMgr->GetOption<uint32>("ZombieOutbreak.Npc.AiIntervalMs", 2000));
    _config.npcBiteCooldownMs =
        sConfigMgr->GetOption<uint32>("ZombieOutbreak.Npc.BiteCooldownSec", 5) * IN_MILLISECONDS;
    _config.npcChatChance = std::min<uint32>(100, sConfigMgr->GetOption<uint32>("ZombieOutbreak.Npc.ChatChance", 20));
    _config.maxInfectedNpcs = sConfigMgr->GetOption<uint32>("ZombieOutbreak.MaxInfectedNpcs", 0);
    _config.maxInfectedNpcsPerZone = sConfigMgr->GetOption<uint32>("ZombieOutbreak.MaxInfectedNpcsPerZone", 0);
    _config.announceSpread = sConfigMgr->GetOption<bool>("ZombieOutbreak.Announce.Spread", true);

    _config.scheduleEnable = sConfigMgr->GetOption<bool>("ZombieOutbreak.Schedule.Enable", false);
    _config.scheduleCheckMinutes = std::max<uint32>(1,
        sConfigMgr->GetOption<uint32>("ZombieOutbreak.Schedule.CheckMinutes", 60));
    _config.scheduleChance = std::min<uint32>(100, sConfigMgr->GetOption<uint32>("ZombieOutbreak.Schedule.Chance", 10));
    _config.scheduleMinDaysBetween = sConfigMgr->GetOption<uint32>("ZombieOutbreak.Schedule.MinDaysBetween", 7);
    _config.scheduleMinRealPlayers = sConfigMgr->GetOption<uint32>("ZombieOutbreak.Schedule.MinRealPlayers", 1);
    _config.botsKeepOnline = sConfigMgr->GetOption<bool>("ZombieOutbreak.Bots.KeepOnline", true);
    _config.removeOldCures = sConfigMgr->GetOption<bool>("ZombieOutbreak.Cure.RemoveOnNewOutbreak", true);
    _config.addonEnable = sConfigMgr->GetOption<bool>("ZombieOutbreak.Addon.Enable", true);
    _config.addonIntervalSec = std::max<uint32>(5,
        sConfigMgr->GetOption<uint32>("ZombieOutbreak.Addon.IntervalSec", 30));

    _config.botsEnable = sConfigMgr->GetOption<bool>("ZombieOutbreak.Bots.Enable", true);
    _config.botsHunt = sConfigMgr->GetOption<bool>("ZombieOutbreak.Bots.Hunt", true);
    _config.botsRespectGroups = sConfigMgr->GetOption<bool>("ZombieOutbreak.Bots.RespectRealPlayerGroups", true);
    _config.wakeZones = sConfigMgr->GetOption<bool>("ZombieOutbreak.WakeBots", true);
    _config.wakeZonesOnSpread = sConfigMgr->GetOption<bool>("ZombieOutbreak.WakeBotsOnSpread", true);
    _config.botSeekRadius = sConfigMgr->GetOption<float>("ZombieOutbreak.Bots.SeekRadius", 40.0f);
    _config.botAiIntervalMs = std::max<uint32>(500,
        sConfigMgr->GetOption<uint32>("ZombieOutbreak.Bots.AiIntervalMs", 2000));
    _config.botSeekerPercent = std::min<uint32>(100,
        sConfigMgr->GetOption<uint32>("ZombieOutbreak.Bots.SeekerPercent", 10));
    _config.botCureRealPlayerChance = std::min<uint32>(100,
        sConfigMgr->GetOption<uint32>("ZombieOutbreak.Bots.CureRealPlayerChance", 5));
    _config.botRealPlayerRange = sConfigMgr->GetOption<float>("ZombieOutbreak.Bots.RealPlayerRange", 300.0f);
    _config.botCurerIdleMinutes = sConfigMgr->GetOption<uint32>("ZombieOutbreak.Bots.CurerIdleMinutes", 10);
    _config.botCuredGetCure = sConfigMgr->GetOption<bool>("ZombieOutbreak.Bots.CuredGetCure", true);
    _config.botSelfCureMinMinutes = sConfigMgr->GetOption<uint32>("ZombieOutbreak.Bots.SelfCureMinMinutes", 5);
    _config.botSelfCureMaxMinutes = std::max(_config.botSelfCureMinMinutes,
        sConfigMgr->GetOption<uint32>("ZombieOutbreak.Bots.SelfCureMaxMinutes", 60));
    _config.botAnnounceLines = ParseTextList(sConfigMgr->GetOption<std::string>("ZombieOutbreak.Bots.AnnounceLines",
        "Hold still, %s! I've got the Apothecary's cure!|%s! Don't move, this is going to sting!|"
        "Coming for you, %s! Cure incoming!"));

    // At first load the DBC data isn't there yet; OnStartup validates it.
    if (reload)
        LoadSpellData();
}

void OutbreakMgr::LoadSpellData()
{
    _config.zones.clear();
    for (uint32 zoneId : ParseIdList(_config.zonesRaw))
    {
        AreaTableEntry const* area = sAreaTableStore.LookupEntry(zoneId);
        if (!area || area->zone != 0)
        {
            LOG_ERROR("module", "ZombieOutbreak: {} in ZombieOutbreak.Zones is not a zone, skipped.", zoneId);
            continue;
        }

        _config.zones.push_back(zoneId);
    }

    _config.auras.clear();
    for (uint32 spellId : ParseIdList(_config.aurasRaw))
    {
        if (!sSpellMgr->GetSpellInfo(spellId))
        {
            LOG_ERROR("module", "ZombieOutbreak: {} in ZombieOutbreak.Auras is not a spell, skipped.", spellId);
            continue;
        }

        _config.auras.push_back(spellId);
    }

    if (_config.debuffSpell && !sSpellMgr->GetSpellInfo(_config.debuffSpell))
    {
        LOG_ERROR("module", "ZombieOutbreak: DebuffSpell {} is not a spell, debuff disabled.", _config.debuffSpell);
        _config.debuffSpell = 0;
    }

    if (_config.biteEnable && (!sSpellMgr->GetSpellInfo(_config.biteSpell) ||
        !sSpellMgr->GetSpellInfo(_config.biteEffectSpell)))
    {
        LOG_ERROR("module", "ZombieOutbreak: Bite.Spell {} or Bite.EffectSpell {} is not a spell, Bite disabled.",
            _config.biteSpell, _config.biteEffectSpell);
        _config.biteEnable = false;
    }

    if (_config.feastEnable && !sSpellMgr->GetSpellInfo(_config.feastSpell))
    {
        LOG_ERROR("module", "ZombieOutbreak: Feast.Spell {} is not a spell, Feast disabled.", _config.feastSpell);
        _config.feastEnable = false;
    }

    _config.groanSounds.clear();
    for (uint32 soundId : ParseIdList(_config.groanSoundsRaw))
    {
        if (!sSoundEntriesStore.LookupEntry(soundId))
        {
            LOG_ERROR("module", "ZombieOutbreak: sound {} in Groans.Sounds does not exist, skipped.", soundId);
            continue;
        }

        _config.groanSounds.push_back(soundId);
    }

    if (_config.combatSound && !sSoundEntriesStore.LookupEntry(_config.combatSound))
        _config.combatSound = 0;
}

void OutbreakMgr::OnStartup()
{
    LoadSpellData();
    sRandomPlayerbotMgr.SetBotChatFilter([](Player* bot, std::string& msg) { sOutbreakMgr->OnBotChat(bot, msg); });

    // A restart never resumes spreading, so the cure quest starts out unavailable.
    SetQuestAvailable(false);

    // Infection is saved per character, so a restart lands in the aftermath.
    std::size_t const saved = LoadSavedInfected().size();
    if (saved)
        _phase = OutbreakPhase::Aftermath;

    // Anyone still infected after a restart must be able to buy the cure.
    SetCureForSale(saved > 0);
    sRandomPlayerbotMgr.SetKeepBotsOnline(false);

    CountEligibleNpcs();
    LoadApothecaryLocations();
    RestoreEventState();   // a 7-day outbreak survives restarts

    LOG_INFO("module", "ZombieOutbreak: {} zones in the pool, {} characters still infected, {} NPCs can be infected.",
        _config.zones.size(), saved, _totalNpcs);
}

void OutbreakMgr::Update(uint32 diff)
{
    std::string containedBy;
    {
        std::lock_guard<std::mutex> guard(_lock);
        containedBy.swap(_pendingContainedBy);
    }

    if (!containedBy.empty())
        EndSpreading(containedBy);

    if (GetPhase() == OutbreakPhase::Spreading && GameTime::GetGameTime().count() >= _spreadEndsAt.load())
        EndSpreading("");

    CheckSchedule(diff);

    if (_pickSeekers.exchange(false))
        PickSeekers();

    _statusTimer += diff;
    if (_statusTimer >= _config.addonIntervalSec * IN_MILLISECONDS)
    {
        _statusTimer = 0;
        RebuildSnapshot();
        UpdateForcedZones();
        BroadcastStatus();
    }

    if (GetPhase() == OutbreakPhase::Aftermath)
    {
        _cleanCheckTimer += diff;
        if (_cleanCheckTimer >= CLEAN_CHECK_INTERVAL)
        {
            _cleanCheckTimer = 0;
            CureOfflineBots();
            CheckAllClean();
        }
    }

    std::vector<std::string> messages;
    {
        std::lock_guard<std::mutex> guard(announceLock);
        messages.swap(_pendingAnnouncements);
    }

    for (std::string const& message : messages)
    {
        std::string const line = "|cff7fff00[Outbreak]|r " + message;
        for (auto const& [accountId, session] : sWorldSessionMgr->GetAllSessions())
        {
            if (!session || !session->GetPlayer() || !session->GetPlayer()->IsInWorld())
                continue;

            ChatHandler(session).SendSysMessage(line);
            if (_config.announceScreenText)
                session->SendAreaTriggerMessage(message);
        }
    }
}

bool OutbreakMgr::Start(uint32 zoneId, std::string& error)
{
    if (!_config.enable)
    {
        error = "The outbreak event is disabled (ZombieOutbreak.Enable = 0).";
        return false;
    }

    if (GetPhase() == OutbreakPhase::Spreading)
    {
        error = Acore::StringFormat("An outbreak is already spreading in {}.", ZoneName(GetZone()));
        return false;
    }

    if (!zoneId)
    {
        if (_config.zones.empty())
        {
            error = "ZombieOutbreak.Zones has no valid zones.";
            return false;
        }

        zoneId = Acore::Containers::SelectRandomContainerElement(_config.zones);
    }

    {
        std::lock_guard<std::mutex> guard(_lock);
        _patientZero.Clear();
        _patientZeroName.clear();
        _announcedZones.clear();
        _announcedZones.insert(zoneId);   // the start message already names this zone
    }

    if (_config.removeOldCures)
        RemoveAllCures();

    _zoneId = zoneId;
    _eventStamp = uint32(GameTime::GetGameTime().count());   // new event: old quest immunity no longer counts
    _spreadEndsAt = GameTime::GetGameTime().count() + int64(_config.durationMinutes) * MINUTE;
    _phase = OutbreakPhase::Spreading;
    SetCureForSale(false);   // nobody has worked it out yet
    SetEventActive(true);

    LOG_INFO("module", "ZombieOutbreak: outbreak started in {} ({}) for {} minutes.",
        ZoneName(zoneId), zoneId, _config.durationMinutes);

    if (_config.announceStart)
        Announce(Acore::StringFormat("An infection has broken out in {}!", ZoneName(zoneId)));

    return true;
}

void OutbreakMgr::EndSpreading(std::string const& curedBy)
{
    if (GetPhase() != OutbreakPhase::Spreading)
        return;

    _phase = OutbreakPhase::Aftermath;
    ++_npcGeneration;        // infected NPCs cure themselves on their next update
    sWorldState->setWorldState(30502, uint64(GameTime::GetGameTime().count()));   // last end, for the scheduler
    SetEventActive(false);
    // Contained by the quest, or burned out: either way the infected need to be able to buy the cure now.
    SetCureForSale(true);
    LOG_INFO("module", "ZombieOutbreak: spreading ended ({}).", curedBy.empty() ? "timer" : curedBy);

    if (_config.announceContained)
    {
        if (curedBy.empty())
            Announce("The plague has burned itself out. Apothecary Grimsby now sells a cure for the infected.");
        else
            Announce(Acore::StringFormat("{} has replicated the Apothecary's immunity! "
                "The outbreak is contained, and Apothecary Grimsby now sells the cure.", curedBy));
    }

    CheckAllClean();
}

void OutbreakMgr::Stop()
{
    bool const wasActive = GetPhase() != OutbreakPhase::Idle;
    uint32 const cured = CureAll();
    bool const wasSpreading = GetPhase() == OutbreakPhase::Spreading;
    _phase = OutbreakPhase::Idle;
    ++_npcGeneration;
    if (wasSpreading)
        sWorldState->setWorldState(30502, uint64(GameTime::GetGameTime().count()));

    SetEventActive(false);
    SetCureForSale(false);
    ResetAllBots();
    _zoneId = 0;

    LOG_INFO("module", "ZombieOutbreak: stopped by a GM, {} characters cured.", cured);
    if (wasActive && _config.announceContained)
        Announce("The outbreak is over. Everyone has been cured.");
}

void OutbreakMgr::SetTimeLeft(uint32 minutes)
{
    _spreadEndsAt = GameTime::GetGameTime().count() + int64(minutes) * MINUTE;
}

int64 OutbreakMgr::GetSecondsLeft() const
{
    if (GetPhase() != OutbreakPhase::Spreading)
        return 0;

    return std::max<int64>(0, _spreadEndsAt.load() - GameTime::GetGameTime().count());
}

bool OutbreakMgr::IsInfected(Player* player)
{
    return player->GetPlayerSetting(SETTING_SOURCE, SETTING_INFECTED).IsEnabled();
}

bool OutbreakMgr::IsImmune(Player* player)
{
    uint32 const stamp = _eventStamp.load();
    return stamp && player->GetPlayerSetting(SETTING_SOURCE, SETTING_IMMUNE).value == stamp;
}

// Turned in "Replicate the Immunity": cure, immunity for this outbreak, and the
// first turn-in while spreading ends the outbreak (done in Update, on the world thread).
void OutbreakMgr::OnCureQuestRewarded(Player* player)
{
    if (IsInfected(player))
        Cure(player);

    if (_config.cureQuestImmunity && _eventStamp.load())
    {
        player->UpdatePlayerSetting(SETTING_SOURCE, SETTING_IMMUNE, _eventStamp.load());
        ChatHandler(player->GetSession()).SendSysMessage(
            "|cff7fff00You are immune|r to the infection for the rest of this outbreak.");
    }

    Debug(Acore::StringFormat("{} completed the cure quest", player->GetName()));

    if (GetPhase() != OutbreakPhase::Spreading)
        return;

    std::lock_guard<std::mutex> guard(_lock);
    if (_pendingContainedBy.empty())
        _pendingContainedBy = player->GetName();
}

void OutbreakMgr::Infect(Player* player, bool patientZero)
{
    if (!player || IsInfected(player))
        return;

    player->UpdatePlayerSetting(SETTING_SOURCE, SETTING_INFECTED, 1);
    {
        std::lock_guard<std::mutex> guard(_lock);
        _onlineInfected.insert(player->GetGUID());
        if (patientZero)
        {
            _patientZero = player->GetGUID();
            _patientZeroName = player->GetName();
        }
    }

    if (player->IsAlive())
        ApplyEffects(player);

    LearnSkills(player);

    if (GetPhase() == OutbreakPhase::Idle)
        _phase = OutbreakPhase::Aftermath;

    if (IsBot(player))
        OnBotInfected(player);

    ChatHandler(player->GetSession()).SendSysMessage(
        "|cff7fff00You have been infected!|r Braaains... Only the Apothecary's cure can save you now.");
    Debug(Acore::StringFormat("infected {}{}{}", player->GetName(), IsBot(player) ? " (bot)" : "",
        patientZero ? " as patient zero" : ""));
}

void OutbreakMgr::Cure(Player* player)
{
    if (!player || !IsInfected(player))
        return;

    player->UpdatePlayerSetting(SETTING_SOURCE, SETTING_INFECTED, 0);
    {
        std::lock_guard<std::mutex> guard(_lock);
        _onlineInfected.erase(player->GetGUID());
    }

    RemoveEffects(player);
    UnlearnSkills(player);
    if (IsBot(player))
        OnBotCured(player);
    ChatHandler(player->GetSession()).SendSysMessage("|cff7fff00You have been cured.|r You feel much less dead.");
    Debug(Acore::StringFormat("cured {}", player->GetName()));
}

uint32 OutbreakMgr::CureAll()
{
    uint32 cured = 0;
    for (ObjectGuid::LowType lowGuid : LoadSavedInfected())
    {
        if (ObjectAccessor::FindConnectedPlayer(ObjectGuid::Create<HighGuid::Player>(lowGuid)))
            continue; // online players are handled below with their in-memory state

        PlayerSettingsStore::UpdateSetting(lowGuid, SETTING_SOURCE, SETTING_INFECTED, 0);
        ++cured;
    }

    std::vector<ObjectGuid> online;
    {
        std::lock_guard<std::mutex> guard(_lock);
        online.assign(_onlineInfected.begin(), _onlineInfected.end());
    }

    for (ObjectGuid const& guid : online)
    {
        if (Player* player = ObjectAccessor::FindConnectedPlayer(guid))
        {
            Cure(player);
            ++cured;
        }
    }

    {
        std::lock_guard<std::mutex> guard(_lock);
        _onlineInfected.clear();
    }

    return cured;
}

// Offline infected bots can't make the trip: cure them in the database, at the rate
// an online bot would get its cure (on average once per mid-point of the window).
void OutbreakMgr::CureOfflineBots()
{
    if (!_cureForSale.load())
        return;

    float const avgMinutes = std::max(1.0f,
        (_config.botSelfCureMinMinutes + _config.botSelfCureMaxMinutes) / 2.0f);
    float const chance = 100.0f / avgMinutes;   // called once a minute
    uint32 cured = 0;
    for (ObjectGuid::LowType lowGuid : LoadSavedInfected())
    {
        ObjectGuid const guid = ObjectGuid::Create<HighGuid::Player>(lowGuid);
        if (ObjectAccessor::FindConnectedPlayer(guid))
            continue; // online: cures itself in OnBotUpdate

        if (!sPlayerbotAIConfig.IsInRandomAccountList(sCharacterCache->GetCharacterAccountIdByGuid(guid)))
            continue; // a real player's character: they have to get the cure themselves

        if (!roll_chance_f(chance))
            continue;

        PlayerSettingsStore::UpdateSetting(lowGuid, SETTING_SOURCE, SETTING_INFECTED, 0);
        ++cured;
    }

    if (cured)
        Debug(Acore::StringFormat("cured {} offline bots", cured));
}

void OutbreakMgr::OnLogin(Player* player)
{
    if (IsInfected(player))
    {
        {
            std::lock_guard<std::mutex> guard(_lock);
            _onlineInfected.insert(player->GetGUID());
        }

        if (player->IsAlive())
            ApplyEffects(player);

        LearnSkills(player); // temporary spells are not saved

        if (GetPhase() == OutbreakPhase::Idle)
            _phase = OutbreakPhase::Aftermath;
    }
    else
        RemoveEffects(player); // leftovers saved from before a cure while offline

    SendStatus(player);
}

void OutbreakMgr::OnLogout(Player* player)
{
    std::lock_guard<std::mutex> guard(_lock);
    _onlineInfected.erase(player->GetGUID());
}

void OutbreakMgr::OnResurrect(Player* player)
{
    if (IsInfected(player))
        ApplyEffects(player);
}

void OutbreakMgr::OnEnterCombat(Unit* unit)
{
    if (!unit || !unit->IsPlayer())
        return;

    Player* player = unit->ToPlayer();
    if (_config.groansEnable && _config.combatSound && IsInfected(player))
        Groan(player, _config.combatSound);

    if (GetPhase() != OutbreakPhase::Spreading)
        return;

    if (player->GetZoneId() != GetZone() || player->IsGameMaster() || IsInfected(player))
        return;

    {
        std::lock_guard<std::mutex> guard(_lock);
        if (!_patientZero.IsEmpty())
            return;

        _patientZero = player->GetGUID(); // claim it before releasing the lock
    }

    Infect(player, true);

    if (_config.announcePatientZero)
    {
        if (_config.announcePatientZeroName)
            Announce(Acore::StringFormat("Patient zero has been found in {}: {}!",
                ZoneName(GetZone()), player->GetName()));
        else
            Announce(Acore::StringFormat("Patient zero has been found in {}...", ZoneName(GetZone())));
    }
}

OutbreakMgr::Counts OutbreakMgr::CountInfected()
{
    Counts counts;
    std::vector<ObjectGuid> online;
    {
        std::lock_guard<std::mutex> guard(_lock);
        online.assign(_onlineInfected.begin(), _onlineInfected.end());
    }

    for (ObjectGuid const& guid : online)
        if (Player* player = ObjectAccessor::FindConnectedPlayer(guid))
            ++(IsBot(player) ? counts.bots : counts.players);

    for (ObjectGuid::LowType lowGuid : LoadSavedInfected())
        if (!ObjectAccessor::FindConnectedPlayer(ObjectGuid::Create<HighGuid::Player>(lowGuid)))
            ++counts.offline;

    return counts;
}

std::string OutbreakMgr::GetPatientZeroName()
{
    std::lock_guard<std::mutex> guard(_lock);
    return _patientZeroName;
}

std::string OutbreakMgr::ZoneName(uint32 zoneId)
{
    if (AreaTableEntry const* area = sAreaTableStore.LookupEntry(zoneId))
        return area->area_name[sWorld->GetDefaultDbcLocale()];

    return Acore::StringFormat("zone {}", zoneId);
}

void OutbreakMgr::Announce(std::string const& message)
{
    LOG_INFO("module", "ZombieOutbreak announce: {}", message);
    if (_config.testLocalOnly)
        return; // test mode: log only

    std::lock_guard<std::mutex> guard(announceLock);
    _pendingAnnouncements.push_back(message);
}

void OutbreakMgr::Debug(std::string const& message) const
{
    if (_config.debug)
        LOG_INFO("module", "ZombieOutbreak debug: {}", message);
}

void OutbreakMgr::ApplyEffects(Player* player)
{
    if (_config.debuffSpell && !player->HasAura(_config.debuffSpell))
        player->AddAura(_config.debuffSpell, player);

    for (uint32 spellId : _config.auras)
        if (!player->HasAura(spellId))
            player->AddAura(spellId, player);
}

void OutbreakMgr::RemoveEffects(Player* player)
{
    if (_config.debuffSpell)
        player->RemoveAurasDueToSpell(_config.debuffSpell);

    // Players who turned on .zombie themselves keep the look.
    if (player->GetPlayerSetting(ZOMBIE_LOOK_SOURCE, 0).IsEnabled())
        return;

    for (uint32 spellId : _config.auras)
        player->RemoveAurasDueToSpell(spellId);
}

void OutbreakMgr::LearnSkills(Player* player)
{
    // Temporary spells: never saved, so they vanish on logout and are re-added at login.
    // addSpell, not learnSpell: for temporary spells learnSpell tells the client twice,
    // which shows every spell twice in the spellbook.
    if (_config.biteEnable && !player->HasSpell(_config.biteSpell))
        player->addSpell(_config.biteSpell, SPEC_MASK_ALL, true, true);

    if (_config.feastEnable && !player->HasSpell(_config.feastSpell))
        player->addSpell(_config.feastSpell, SPEC_MASK_ALL, true, true);
}

void OutbreakMgr::UnlearnSkills(Player* player)
{
    // removeSpell(..., onlyTemporary = true) leaves spells the player really knows,
    // such as the Forsaken racial Cannibalize.
    if (_config.biteEnable)
        player->removeSpell(_config.biteSpell, SPEC_MASK_ALL, true);

    if (_config.feastEnable)
        player->removeSpell(_config.feastSpell, SPEC_MASK_ALL, true);
}

void OutbreakMgr::Groan(Unit* unit, uint32 soundId)
{
    if (soundId)
        unit->PlayDistanceSound(soundId);
}

void OutbreakMgr::OnPlayerUpdate(Player* player, uint32 diff)
{
    if (GetPhase() == OutbreakPhase::Idle || !player->IsAlive())
        return;

    OutbreakPlayerData* data = GetData(player);
    data->sinceCheck += diff;
    if (data->sinceCheck < GROAN_CHECK_INTERVAL)
        return;

    uint32 const elapsed = data->sinceCheck;
    data->sinceCheck = 0;

    // Bots: zombie hunting and the cure economy.
    if (_config.botsEnable && IsBot(player))
        OnBotUpdate(player, elapsed);

    // Cheap test first: the debuff aura is only there while infected and alive.
    if (_config.debuffSpell ? !player->HasAura(_config.debuffSpell) : !IsInfected(player))
        return;

    // NPCs around an infected player catch it.
    if (data->spreadTimer > elapsed)
        data->spreadTimer -= elapsed;
    else
    {
        data->spreadTimer = _config.proximityIntervalMs;
        SpreadFrom(player);
    }

    if (!_config.groansEnable)
        return;

    if (data->groanTimer > elapsed)
    {
        data->groanTimer -= elapsed;
        return;
    }

    data->groanTimer = urand(_config.groanMinSec, _config.groanMaxSec) * IN_MILLISECONDS;

    if (!_config.groanSounds.empty())
        Groan(player, Acore::Containers::SelectRandomContainerElement(_config.groanSounds));

    // Bots don't type, so they get a zombie line now and then instead.
    if (_config.chatEnable && !_config.botLines.empty() && roll_chance_i(_config.botChatChance) && IsBot(player))
        player->Say(Acore::Containers::SelectRandomContainerElement(_config.botLines), LANG_UNIVERSAL);
}

// The bite itself (Bite.EffectSpell, "Bite!"): it does nothing on its own, so infect the target here.
void OutbreakMgr::OnSpellCast(Spell* spell)
{
    if (spell->GetSpellInfo()->Id == _config.cureSpell)
    {
        ThrowCure(spell);
        return;
    }

    if (!_config.biteEnable || spell->GetSpellInfo()->Id != _config.biteEffectSpell)
        return;

    Unit* caster = spell->GetCaster() ? spell->GetCaster()->ToUnit() : nullptr;
    if (!caster)
        return;

    bool const infected = caster->IsPlayer() ? IsInfected(caster->ToPlayer()) :
        caster->IsCreature() && IsInfectedNpc(caster->ToCreature());
    if (!infected)
        return;

    if (_config.groansEnable && !_config.groanSounds.empty())
        Groan(caster, Acore::Containers::SelectRandomContainerElement(_config.groanSounds));

    if (Unit* target = spell->m_targets.GetUnitTarget())
        Bite(caster, target);
}

// One bite from an infected player, bot or NPC. Only infects while spreading.
void OutbreakMgr::Bite(Unit* biter, Unit* target)
{
    if (GetPhase() != OutbreakPhase::Spreading || !target || target == biter || !target->IsAlive())
        return;

    if (Player* victim = target->ToPlayer())
    {
        if (victim->IsGameMaster() || IsInfected(victim))
            return;

        if (IsImmune(victim))
        {
            if (Player* biterPlayer = biter->ToPlayer())
                ChatHandler(biterPlayer->GetSession()).PSendSysMessage("{} is immune to the infection.",
                    victim->GetName());
            return;
        }

        if (!roll_chance_i(_config.biteChance))
            return;

        Debug(Acore::StringFormat("{} bit {}", biter->GetName(), victim->GetName()));
        Infect(victim, false);
    }
    else if (Creature* creature = target->ToCreature())
    {
        if (roll_chance_i(_config.biteChance) && InfectNpc(creature))
            Debug(Acore::StringFormat("{} bit NPC {}", biter->GetName(), creature->GetName()));
    }
}

// The bite effect spell infects through OnSpellCast. A hostile spell can't hit a friendly
// target, so friendly NPCs and players get the effect for show and are infected directly.
void OutbreakMgr::BiteLanded(Player* player, Unit* target)
{
    player->CastSpell(target, _config.biteEffectSpell, true);
    if (!player->IsValidAttackTarget(target))
        Bite(player, target);
}

// The Bite button (Bite.Spell): leap at the target if it's out of reach, then bite.
// The button's own cast always stops here; the server casts the bite itself.
void OutbreakMgr::OnSpellCheckCast(Spell* spell, SpellCastResult& result)
{
    if (spell->GetSpellInfo()->Id == _config.cureSpell)
    {
        CheckCureThrow(spell, result);
        return;
    }

    if (!_config.biteEnable || spell->GetSpellInfo()->Id != _config.biteSpell ||
        _config.biteSpell == _config.biteEffectSpell)
        return; // with button == effect it's a plain melee bite, nothing to do here

    Player* player = spell->GetCaster() ? spell->GetCaster()->ToPlayer() : nullptr;
    if (!player || !player->IsAlive() || !IsInfected(player))
        return;

    result = LeapAndBite(player, spell->m_targets.GetUnitTarget());
}

// Bite the target, leaping at it first if it's out of reach. Also used by infected bots.
// Returns SPELL_FAILED_DONT_REPORT when a bite or leap happened.
SpellCastResult OutbreakMgr::LeapAndBite(Player* player, Unit* target)
{
    if (!target || target == player || !target->IsAlive())
        return SPELL_FAILED_BAD_TARGETS;

    OutbreakPlayerData* data = GetData(player);
    if (data->lastBiteMs && getMSTimeDiff(data->lastBiteMs, getMSTime()) < _config.biteCooldownMs)
        return SPELL_FAILED_NOT_READY;

    float const distance = player->GetDistance(target);
    ObjectGuid const targetGuid = target->GetGUID();

    if (distance <= BITE_REACH)
    {
        data->lastBiteMs = getMSTime();
        player->SetFacingToObject(target);
        BiteLanded(player, target);
        return SPELL_FAILED_DONT_REPORT;
    }

    if (!_config.biteLeap || distance > _config.biteLeapRange)
        return SPELL_FAILED_OUT_OF_RANGE;

    if (player->IsMounted() || player->IsInFlight() || player->GetVehicle() ||
        player->HasUnitState(UNIT_STATE_ROOT | UNIT_STATE_STUNNED))
        return SPELL_FAILED_DONT_REPORT;

    // Land just in front of the target, on the side we're coming from.
    float const angle = target->GetAngle(player);
    float x = target->GetPositionX() + std::cos(angle) * 1.5f;
    float y = target->GetPositionY() + std::sin(angle) * 1.5f;
    float z = target->GetPositionZ();
    player->UpdateAllowedPositionZ(x, y, z);

    float const leapDistance = player->GetDistance(x, y, z);
    constexpr float speedXY = 20.0f;
    constexpr float speedZ = 8.0f;
    player->GetMotionMaster()->MoveJump(x, y, z, speedXY, speedZ);
    data->lastBiteMs = getMSTime();

    uint32 const landMs = uint32(leapDistance / speedXY * IN_MILLISECONDS) + 300;
    player->m_Events.AddEventAtOffset([this, player, targetGuid]()
    {
        if (!player->IsAlive())
            return;

        Unit* victim = ObjectAccessor::GetUnit(*player, targetGuid);
        if (victim && victim->IsAlive() && player->GetDistance(victim) <= LANDED_REACH)
        {
            player->SetFacingToObject(victim);
            BiteLanded(player, victim);
        }
    }, Milliseconds(landMs));

    Debug(Acore::StringFormat("{} leaps {:.1f} yd to bite {}", player->GetName(), distance, target->GetName()));
    return SPELL_FAILED_DONT_REPORT;
}

// Apothecary's Cure: only at an infected player or bot within Cure.ThrowRange.
void OutbreakMgr::CheckCureThrow(Spell* spell, SpellCastResult& result)
{
    Player* thrower = spell->GetCaster() ? spell->GetCaster()->ToPlayer() : nullptr;
    if (!thrower)
        return;

    Unit* target = spell->m_targets.GetUnitTarget();
    Player* patient = target ? target->ToPlayer() : nullptr;
    if (!patient)
    {
        ChatHandler(thrower->GetSession()).SendSysMessage("Throw the cure at an infected player.");
        result = SPELL_FAILED_BAD_TARGETS;
        return;
    }

    if (!IsInfected(patient))
    {
        ChatHandler(thrower->GetSession()).PSendSysMessage("{} is not infected.", patient->GetName());
        result = SPELL_FAILED_BAD_TARGETS;
        return;
    }

    if (patient != thrower && thrower->GetDistance(patient) > _config.cureThrowRange)
        result = SPELL_FAILED_OUT_OF_RANGE;
}

void OutbreakMgr::ThrowCure(Spell* spell)
{
    Player* thrower = spell->GetCaster() ? spell->GetCaster()->ToPlayer() : nullptr;
    Unit* target = spell->m_targets.GetUnitTarget();
    Player* patient = target ? target->ToPlayer() : nullptr;
    if (!thrower || !patient || !IsInfected(patient))
        return;

    Cure(patient);

    if (patient != thrower)
    {
        ChatHandler(patient->GetSession()).PSendSysMessage("{} threw the Apothecary's cure at you.",
            thrower->GetName());
        ChatHandler(thrower->GetSession()).PSendSysMessage("You cured {}.", patient->GetName());
    }

    Debug(Acore::StringFormat("{} cured {} with a thrown cure", thrower->GetName(), patient->GetName()));
}

void OutbreakMgr::SetQuestAvailable(bool available)
{
    if (_config.cureWorldState)
        sWorldState->setWorldState(_config.cureWorldState, available ? 1 : 0);
}

void OutbreakMgr::SetCureForSale(bool forSale)
{
    if (_config.cureShopWorldState)
        sWorldState->setWorldState(_config.cureShopWorldState, forSale ? 1 : 0);

    bool const wasForSale = _cureForSale.exchange(forSale);
    if (forSale && !wasForSale)
        _pickSeekers = true;   // some bots go and buy it (handled in Update)
}

void OutbreakMgr::OnChatMessage(Player* player, uint32 lang, std::string& msg)
{
    if (!_config.chatEnable || _config.chatWords.empty() || lang == LANG_ADDON || msg.empty())
        return;

    if (msg[0] == '.' || msg[0] == '!' || !IsInfected(player) || !roll_chance_i(_config.chatChance))
        return;

    std::string const& word = Acore::Containers::SelectRandomContainerElement(_config.chatWords);

    // Messages with links or colour codes only get a groan added, so nothing breaks.
    if (msg.find('|') != std::string::npos || !urand(0, 1))
    {
        msg += " ... " + word + "...";
        return;
    }

    // Otherwise swap one word for a groan.
    std::vector<std::string_view> words = Acore::Tokenize(msg, ' ', false);
    if (words.size() < 2)
    {
        msg += " ... " + word + "...";
        return;
    }

    std::size_t const pick = urand(0, words.size() - 1);
    std::string out;
    for (std::size_t i = 0; i < words.size(); ++i)
    {
        if (i)
            out += ' ';

        out += i == pick ? word : std::string(words[i]);
    }

    msg = out;
}

// Bots don't send chat packets, so their messages skip OnChatMessage: say, yell, emote and
// whisper come through the core's OnPlayerCanUseChat hook, guild, channels, party and raid
// through the playerbots chat filter (local patch).
void OutbreakMgr::OnBotChat(Player* bot, std::string& msg)
{
    if (bot && IsBot(bot))
        OnChatMessage(bot, LANG_UNIVERSAL, msg);
}

std::vector<ObjectGuid::LowType> OutbreakMgr::LoadSavedInfected()
{
    std::vector<ObjectGuid::LowType> guids;
    if (QueryResult result = CharacterDatabase.Query(
        "SELECT `guid` FROM `character_settings` WHERE `source` = '{}' AND `data` LIKE '1%'", SETTING_SOURCE))
    {
        do
        {
            guids.push_back(result->Fetch()[0].Get<uint32>());
        } while (result->NextRow());
    }

    return guids;
}

void OutbreakMgr::CheckAllClean()
{
    if (GetPhase() != OutbreakPhase::Aftermath)
        return;

    Counts const counts = CountInfected();
    if (counts.players || counts.bots || counts.offline)
        return;

    _phase = OutbreakPhase::Idle;
    _zoneId = 0;
    ResetAllBots();
    LOG_INFO("module", "ZombieOutbreak: nobody is infected any more, event over.");
    if (_config.announceAllClean)
        Announce("The last of the infected has been cured. Azeroth is clean again.");
}

// Infected Samples for the cure quest: kill an infected player or bot in the open world.
void OutbreakMgr::OnPlayerKilled(Player* killer, Player* killed)
{
    if (!_config.sampleFromPlayers || !_config.sampleItem || !killer || !killed || killer == killed)
        return;

    if (killer->GetQuestStatus(_config.cureQuestId) != QUEST_STATUS_INCOMPLETE || !IsInfected(killed))
        return;

    Map* map = killed->GetMap();
    if (!map || map->Instanceable())
        return; // not in dungeons, battlegrounds or arenas

    OutbreakPlayerData* data = GetData(killed);
    uint32 const now = getMSTime();
    uint32 const cooldownMs = _config.sampleVictimCooldownSec * IN_MILLISECONDS;
    if (data->lastSampleMs && getMSTimeDiff(data->lastSampleMs, now) < cooldownMs)
    {
        ChatHandler(killer->GetSession()).PSendSysMessage("{} has nothing left to sample. Try again later.",
            killed->GetName());
        return;
    }

    if (!roll_chance_i(_config.sampleChance))
        return;

    data->lastSampleMs = now;
    killer->AddItem(_config.sampleItem, 1);
    Debug(Acore::StringFormat("{} took a sample from {}", killer->GetName(), killed->GetName()));
}
