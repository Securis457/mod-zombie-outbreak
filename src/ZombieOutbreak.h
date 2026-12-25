/*
 * Zombie Outbreak event: shared state and logic (phases 1-5).
 * See .agents/plans/zombie-outbreak/zombie-outbreak.PLAN.md.
 */

#ifndef MOD_ZOMBIE_OUTBREAK_H
#define MOD_ZOMBIE_OUTBREAK_H

#include "Define.h"
#include "ObjectGuid.h"
#include "Position.h"
#include <atomic>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class Creature;
class Player;
class Spell;
class Unit;
enum SpellCastResult : uint8;

enum class OutbreakPhase : uint8
{
    Idle,       // no event
    Spreading,  // infection spreads
    Aftermath   // spreading over; infected players and bots wait for a cure
};

struct OutbreakConfig
{
    bool enable = true;
    std::string zonesRaw;
    std::vector<uint32> zones;
    uint32 durationMinutes = 10080;   // 7 days
    std::string aurasRaw;
    std::vector<uint32> auras;
    uint32 debuffSpell = 45771;
    bool announceStart = true;
    bool announcePatientZero = true;
    bool announcePatientZeroName = false;
    bool announceContained = true;
    bool announceAllClean = true;
    bool announceScreenText = true;
    bool testLocalOnly = false;
    bool debug = false;

    // Phase 2: zombie skills and flavour
    bool biteEnable = true;
    uint32 biteSpell = 54932;         // the button players and bots get
    uint32 biteEffectSpell = 43948;   // cast on the target to do the actual bite
    uint32 biteChance = 100;
    bool biteLeap = true;
    float biteLeapRange = 25.0f;
    uint32 biteCooldownMs = 3000;
    bool feastEnable = true;
    uint32 feastSpell = 20577;
    bool groansEnable = true;
    std::string groanSoundsRaw;
    std::vector<uint32> groanSounds;
    uint32 groanMinSec = 40;
    uint32 groanMaxSec = 120;
    uint32 combatSound = 1473;
    bool chatEnable = true;
    uint32 chatChance = 25;
    std::vector<std::string> chatWords;
    uint32 botChatChance = 30;
    std::vector<std::string> botLines;

    // Phase 3: the Apothecary, his quest and the cure
    bool cureQuestEnable = true;
    uint32 cureQuestId = 30500;
    uint32 cureWorldState = 30500;       // 1 while spreading: quest offered
    uint32 cureShopWorldState = 30501;   // 1 once the cure is discovered: shop sells it
    bool cureQuestImmunity = true;
    uint32 cureSpell = 48309;
    uint32 cureItem = 2462;
    uint32 sampleItem = 5438;
    uint32 sampleChance = 100;
    bool sampleFromPlayers = true;        // infected players and bots killed in the open world
    bool sampleFromNpcs = false;          // infected NPCs
    uint32 sampleVictimCooldownSec = 300; // one sample per victim per this long (stops kill farming)
    float cureThrowRange = 30.0f;
    uint32 apothecaryEntry = 601100;

    // Phase 4: NPCs
    bool npcEnable = true;
    bool proximityEnable = true;
    float proximityRadius = 5.0f;
    uint32 proximityChance = 20;
    uint32 proximityIntervalMs = 2000;
    std::vector<uint32> npcTypes;          // creature types that can be infected
    bool npcExcludeService = false;
    bool npcExcludeGuards = false;
    float npcSeekRadius = 30.0f;
    float npcWanderRadius = 12.0f;         // shamble around when there's nothing to bite (0 = stand)
    uint32 npcAiIntervalMs = 2000;
    uint32 npcBiteCooldownMs = 5000;
    uint32 npcChatChance = 20;
    uint32 maxInfectedNpcs = 0;          // 0 = no cap
    uint32 maxInfectedNpcsPerZone = 0;
    bool announceSpread = true;

    // Phase 4: trigger, bots, status feed
    bool scheduleEnable = false;
    uint32 scheduleCheckMinutes = 60;
    uint32 scheduleChance = 10;
    uint32 scheduleMinDaysBetween = 7;
    uint32 scheduleMinRealPlayers = 1;
    bool botsKeepOnline = true;
    bool removeOldCures = true;
    bool addonEnable = true;
    uint32 addonIntervalSec = 30;

    // Phase 5: bots
    bool botsEnable = true;
    bool botsHunt = true;
    bool botsRespectGroups = true;
    bool wakeZones = true;
    bool wakeZonesOnSpread = true;
    float botSeekRadius = 40.0f;
    uint32 botAiIntervalMs = 2000;
    uint32 botSeekerPercent = 10;
    uint32 botCureRealPlayerChance = 5;
    float botRealPlayerRange = 300.0f;
    uint32 botCurerIdleMinutes = 10;
    bool botCuredGetCure = true;          // a cured bot gets the cure on the spot (once it's discovered)
    uint32 botSelfCureMinMinutes = 5;     // once the cure is on sale, an infected bot goes and gets
    uint32 botSelfCureMaxMinutes = 60;    // cured somewhere in this window (offline bots too)
    std::vector<std::string> botAnnounceLines;
};

class OutbreakMgr
{
public:
    static OutbreakMgr* instance();

    // Config and startup
    void LoadConfig(bool reload);
    void LoadSpellData();   // validates spell/zone IDs; needs DBC data
    void OnStartup();
    OutbreakConfig const& Config() const { return _config; }
    void SetDebug(bool on) { _config.debug = on; }

    // Main-thread tick: timers and queued announcements
    void Update(uint32 diff);

    // Event control
    bool Start(uint32 zoneId, std::string& error);
    void EndSpreading(std::string const& curedBy);   // empty = timer ran out
    void Stop();                                      // end and cure everyone
    void SetTimeLeft(uint32 minutes);

    // Scheduler (automatic outbreaks)
    struct ScheduleInfo
    {
        uint32 nextCheckSec = 0;     // until the next automatic check
        int64 sinceLastEndSec = -1;  // -1 = no outbreak has ended yet
        uint32 realPlayers = 0;      // online, not bots, not GMs
        std::string blocker;         // why a check would not start one; empty = it rolls the chance
    };
    ScheduleInfo GetScheduleInfo();
    std::string RunScheduleCheck();  // one check now, as the timer would; returns what happened

    OutbreakPhase GetPhase() const { return _phase.load(); }
    uint32 GetZone() const { return _zoneId.load(); }
    int64 GetSecondsLeft() const;

    // Infection of players and bots
    bool IsInfected(Player* player);
    bool IsImmune(Player* player);
    void OnCureQuestRewarded(Player* player);
    void Infect(Player* player, bool patientZero);
    void Cure(Player* player);
    uint32 CureAll();

    // Hooks
    void OnLogin(Player* player);
    void OnLogout(Player* player);
    void OnResurrect(Player* player);
    void OnEnterCombat(Unit* unit);
    void OnPlayerUpdate(Player* player, uint32 diff);
    void OnSpellCast(Spell* spell);                               // the bite itself
    void OnSpellCheckCast(Spell* spell, SpellCastResult& result); // leap, then bite
    void OnChatMessage(Player* player, uint32 lang, std::string& msg);
    void OnBotChat(Player* bot, std::string& msg);               // say, yell, emote, whisper, guild, channels, party

    // NPCs (phase 4)
    void OnCreatureUpdate(Creature* creature, uint32 diff);
    void OnCreatureRemove(Creature* creature);
    void OnCreatureKilled(Player* killer, Creature* killed);
    void OnPlayerKilled(Player* killer, Player* killed);
    bool IsInfectedNpc(Creature* creature);
    bool InfectNpc(Creature* creature);
    void CureNpc(Creature* creature);

    // Status
    struct Counts { uint32 players = 0; uint32 bots = 0; uint32 offline = 0; };
    Counts CountInfected();

    struct Snapshot                         // rebuilt every few seconds on the world thread
    {
        uint32 infectedOnline = 0;          // players and bots
        uint32 totalOnline = 0;
        uint32 infectedNpcs = 0;
        uint32 totalNpcs = 0;
        std::unordered_map<uint32, uint32> infectedByZone;   // players, bots and NPCs
    };
    Snapshot GetSnapshot();
    void SendStatus(Player* player);        // addon feed for one player
    std::string GetPatientZeroName();

    static std::string ZoneName(uint32 zoneId);
    static std::vector<Player*> PlayersInWorld();   // real players and bots (bots have no session-list entry)
    std::vector<uint32> const& Zones() const { return _config.zones; }

    void Announce(std::string const& message);
    void Debug(std::string const& message) const;

private:
    OutbreakMgr() = default;

    void ApplyEffects(Player* player);
    void RemoveEffects(Player* player);
    void LearnSkills(Player* player);
    void UnlearnSkills(Player* player);
    void Groan(Unit* unit, uint32 soundId);
    void SetQuestAvailable(bool available);
    void SetCureForSale(bool forSale);
    void CheckCureThrow(Spell* spell, SpellCastResult& result);
    void ThrowCure(Spell* spell);
    std::vector<ObjectGuid::LowType> LoadSavedInfected();
    void CheckAllClean();
    void SetEventActive(bool spreading);    // bots, quest, persistence
    void SaveEventState();
    void RestoreEventState();
    void RemoveAllCures();
    void CheckSchedule(uint32 diff);
    void RebuildSnapshot();
    void BroadcastStatus();
    void SpreadFrom(Unit* source);
    void RunNpcAi(Creature* creature);
    bool IsEligibleNpc(Creature* creature);
    void Bite(Unit* biter, Unit* target);
    void CountEligibleNpcs();
    SpellCastResult LeapAndBite(Player* player, Unit* target);
    void BiteLanded(Player* player, Unit* target);

    // Bots (phase 5, OutbreakBots.cpp)
    void OnBotUpdate(Player* bot, uint32 elapsed);
    void OnBotInfected(Player* bot);
    void OnBotCured(Player* bot);
    void PickSeekers();
    void ResetAllBots();
    void UpdateForcedZones();
    void LoadApothecaryLocations();
    void BotHunt(Player* bot);
    void BotSeek(Player* bot);
    void BotCure(Player* bot);
    void BotSelfCure(Player* bot);
    void CureOfflineBots();
    Unit* FindBiteTarget(Unit* hunter, float radius);

    OutbreakConfig _config;

    std::atomic<OutbreakPhase> _phase{ OutbreakPhase::Idle };
    std::atomic<uint32> _zoneId{ 0 };
    std::atomic<int64> _spreadEndsAt{ 0 };
    std::atomic<uint32> _eventStamp{ 0 };                // start time; quest immunity is tied to it

    std::mutex _lock;                                   // guards the fields below
    ObjectGuid _patientZero;
    std::string _patientZeroName;
    std::unordered_set<ObjectGuid> _onlineInfected;
    std::vector<std::string> _pendingAnnouncements;
    std::string _pendingContainedBy;                     // first cure quest turn-in, handled in Update

    std::unordered_map<ObjectGuid, uint32> _infectedNpcs;  // creature -> zone
    std::unordered_set<uint32> _announcedZones;
    Snapshot _snapshot;

    std::atomic<uint32> _infectedNpcCount{ 0 };
    std::atomic<uint32> _npcGeneration{ 0 };           // bumped when the spreading ends: NPCs cure themselves
    uint32 _totalNpcs = 0;

    std::atomic<bool> _cureForSale{ false };
    std::atomic<bool> _pickSeekers{ false };
    WorldLocation _apothecaryAlliance;
    WorldLocation _apothecaryHorde;

    uint32 _cleanCheckTimer = 0;
    uint32 _scheduleTimer = 0;
    uint32 _statusTimer = 0;
};

#define sOutbreakMgr OutbreakMgr::instance()

#endif
