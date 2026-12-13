/*
 * Zombie Outbreak event: hooks, the Apothecary and commands (phases 1-4).
 */

#include "AllCreatureScript.h"
#include "AllSpellScript.h"
#include "Chat.h"
#include "CommandScript.h"
#include "Creature.h"
#include "CreatureScript.h"
#include "Player.h"
#include "PlayerScript.h"
#include "QuestDef.h"
#include "ScriptMgr.h"
#include "ScriptedGossip.h"
#include "StringConvert.h"
#include "StringFormat.h"
#include "UnitScript.h"
#include "WorldScript.h"
#include "ZombieOutbreak.h"

using namespace Acore::ChatCommands;

class OutbreakWorldScript : public WorldScript
{
public:
    OutbreakWorldScript() : WorldScript("OutbreakWorldScript",
        { WORLDHOOK_ON_AFTER_CONFIG_LOAD, WORLDHOOK_ON_STARTUP, WORLDHOOK_ON_UPDATE }) { }

    void OnAfterConfigLoad(bool reload) override
    {
        sOutbreakMgr->LoadConfig(reload);
    }

    void OnStartup() override
    {
        sOutbreakMgr->OnStartup();
    }

    void OnUpdate(uint32 diff) override
    {
        sOutbreakMgr->Update(diff);
    }
};

class OutbreakPlayerScript : public PlayerScript
{
public:
    OutbreakPlayerScript() : PlayerScript("OutbreakPlayerScript",
        { PLAYERHOOK_ON_LOGIN, PLAYERHOOK_ON_LOGOUT, PLAYERHOOK_ON_PLAYER_RESURRECT,
          PLAYERHOOK_ON_UPDATE, PLAYERHOOK_ON_BEFORE_SEND_CHAT_MESSAGE, PLAYERHOOK_ON_CREATURE_KILL,
          PLAYERHOOK_ON_PVP_KILL, PLAYERHOOK_ON_UPDATE_ZONE, PLAYERHOOK_CAN_PLAYER_USE_CHAT,
          PLAYERHOOK_CAN_PLAYER_USE_PRIVATE_CHAT }) { }

    using PlayerScript::OnPlayerCanUseChat;

    // Bots' say, yell and emote (real players' chat is handled in OnPlayerBeforeSendChatMessage).
    bool OnPlayerCanUseChat(Player* player, uint32 /*type*/, uint32 /*lang*/, std::string& msg) override
    {
        sOutbreakMgr->OnBotChat(player, msg);
        return true;
    }

    // Bots' whispers.
    bool OnPlayerCanUseChat(Player* player, uint32 /*type*/, uint32 /*lang*/, std::string& msg,
        Player* /*receiver*/) override
    {
        sOutbreakMgr->OnBotChat(player, msg);
        return true;
    }

    void OnPlayerLogin(Player* player) override
    {
        sOutbreakMgr->OnLogin(player);
    }

    void OnPlayerLogout(Player* player) override
    {
        sOutbreakMgr->OnLogout(player);
    }

    // Dying strips the auras; put them back once the player is alive again.
    void OnPlayerResurrect(Player* player, float /*restorePercent*/, bool& /*applySickness*/) override
    {
        sOutbreakMgr->OnResurrect(player);
    }

    // Groans and bot zombie lines.
    void OnPlayerUpdate(Player* player, uint32 diff) override
    {
        sOutbreakMgr->OnPlayerUpdate(player, diff);
    }

    // Infected players' chat sometimes turns into groaning.
    void OnPlayerBeforeSendChatMessage(Player* player, uint32& /*type*/, uint32& lang, std::string& msg) override
    {
        sOutbreakMgr->OnChatMessage(player, lang, msg);
    }

    // Infected NPCs are cured when killed (and drop samples if enabled).
    void OnPlayerCreatureKill(Player* killer, Creature* killed) override
    {
        sOutbreakMgr->OnCreatureKilled(killer, killed);
    }

    // Infected players and bots drop samples for the cure quest.
    void OnPlayerPVPKill(Player* killer, Player* killed) override
    {
        sOutbreakMgr->OnPlayerKilled(killer, killed);
    }

    // Tell the addon right away when the player enters a zone.
    void OnPlayerUpdateZone(Player* player, uint32 /*newZone*/, uint32 /*newArea*/) override
    {
        sOutbreakMgr->SendStatus(player);
    }
};

// Infected NPCs: spreading, AI and self-cure.
class OutbreakCreatureScript : public AllCreatureScript
{
public:
    OutbreakCreatureScript() : AllCreatureScript("OutbreakCreatureScript") { }

    void OnAllCreatureUpdate(Creature* creature, uint32 diff) override
    {
        sOutbreakMgr->OnCreatureUpdate(creature, diff);
    }

    void OnCreatureRemoveWorld(Creature* creature) override
    {
        sOutbreakMgr->OnCreatureRemove(creature);
    }
};

// Bite (on cast) and Feast's leap (on cast check).
class OutbreakSpellScript : public AllSpellScript
{
public:
    OutbreakSpellScript() : AllSpellScript("OutbreakSpellScript",
        { ALLSPELLHOOK_ON_SPELL_CHECK_CAST, ALLSPELLHOOK_ON_CAST }) { }

    void OnSpellCheckCast(Spell* spell, bool /*strict*/, SpellCastResult& result) override
    {
        sOutbreakMgr->OnSpellCheckCast(spell, result);
    }

    void OnSpellCast(Spell* spell, Unit* /*caster*/, SpellInfo const* /*spellInfo*/, bool /*skipCheck*/) override
    {
        sOutbreakMgr->OnSpellCast(spell);
    }
};

// Patient zero: the first player or bot in the outbreak zone to enter combat.
class OutbreakUnitScript : public UnitScript
{
public:
    OutbreakUnitScript() : UnitScript("OutbreakUnitScript", true, { UNITHOOK_ON_UNIT_ENTER_COMBAT }) { }

    void OnUnitEnterCombat(Unit* unit, Unit* /*victim*/) override
    {
        sOutbreakMgr->OnEnterCombat(unit);
    }
};

// Apothecary Grimsby: offers "Replicate the Immunity" (only while spreading, via
// a world-state condition) and sells the Apothecary's Cure.
class npc_outbreak_apothecary : public CreatureScript
{
public:
    npc_outbreak_apothecary() : CreatureScript("npc_outbreak_apothecary") { }

    static constexpr uint32 GREETING_TEXT = 601100;

    bool OnGossipHello(Player* player, Creature* creature) override
    {
        ClearGossipMenuFor(player);

        if (creature->IsQuestGiver())
            player->PrepareQuestMenu(creature->GetGUID());

        AddGossipItemFor(player, GOSSIP_ICON_VENDOR, "Let me see your cures.", GOSSIP_SENDER_MAIN, GOSSIP_ACTION_TRADE);
        SendGossipMenuFor(player, GREETING_TEXT, creature->GetGUID());
        return true;
    }

    bool OnGossipSelect(Player* player, Creature* creature, uint32 /*sender*/, uint32 action) override
    {
        CloseGossipMenuFor(player);
        if (action == GOSSIP_ACTION_TRADE)
            player->GetSession()->SendListInventory(creature->GetGUID());

        return true;
    }

    bool OnQuestReward(Player* player, Creature* /*creature*/, Quest const* quest, uint32 /*opt*/) override
    {
        if (quest->GetQuestId() == sOutbreakMgr->Config().cureQuestId)
            sOutbreakMgr->OnCureQuestRewarded(player);

        return false; // keep the default handling
    }
};

class OutbreakCommandScript : public CommandScript
{
public:
    OutbreakCommandScript() : CommandScript("OutbreakCommandScript") { }

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable outbreakTable =
        {
            { "",       HandleInfo,   SEC_PLAYER,     Console::No },
            { "info",   HandleInfo,   SEC_PLAYER,     Console::No },
            { "start",  HandleStart,  SEC_GAMEMASTER, Console::No },
            { "end",    HandleEnd,    SEC_GAMEMASTER, Console::Yes },
            { "stop",   HandleStop,   SEC_GAMEMASTER, Console::Yes },
            { "status", HandleStatus, SEC_GAMEMASTER, Console::Yes },
            { "infect", HandleInfect, SEC_GAMEMASTER, Console::No },
            { "cure",   HandleCure,   SEC_GAMEMASTER, Console::No },
            { "time",   HandleTime,   SEC_GAMEMASTER, Console::Yes },
            { "zones",  HandleZones,  SEC_GAMEMASTER, Console::Yes },
            { "debug",  HandleDebug,  SEC_GAMEMASTER, Console::Yes },
            { "schedule", HandleSchedule, SEC_GAMEMASTER, Console::Yes },
        };

        static ChatCommandTable commandTable =
        {
            { "outbreak", outbreakTable },
        };

        return commandTable;
    }

    // .outbreak / .outbreak info: status for everyone
    static bool HandleInfo(ChatHandler* handler)
    {
        Player* player = handler->GetPlayer();
        OutbreakPhase const phase = sOutbreakMgr->GetPhase();
        if (phase == OutbreakPhase::Idle)
        {
            handler->SendSysMessage("|cff7fff00[Outbreak]|r No outbreak right now. Azeroth is clean.");
            return true;
        }

        OutbreakMgr::Snapshot const snap = sOutbreakMgr->GetSnapshot();
        auto percent = [](uint32 part, uint32 total) { return total ? part * 100 / total : 0; };

        if (phase == OutbreakPhase::Spreading)
        {
            int64 const left = sOutbreakMgr->GetSecondsLeft();
            handler->PSendSysMessage("|cff7fff00[Outbreak]|r Spreading from {}. {}d {}h {}m left unless someone "
                "replicates the Apothecary's immunity.", OutbreakMgr::ZoneName(sOutbreakMgr->GetZone()),
                left / DAY, (left % DAY) / HOUR, (left % HOUR) / MINUTE);
        }
        else
            handler->SendSysMessage("|cff7fff00[Outbreak]|r The spreading has stopped. "
                "Apothecary Grimsby sells the cure for those still infected.");

        handler->PSendSysMessage("Infected: {}% of players online ({} of {}), {}% of NPCs ({} of {}).",
            percent(snap.infectedOnline, snap.totalOnline), snap.infectedOnline, snap.totalOnline,
            percent(snap.infectedNpcs, snap.totalNpcs), snap.infectedNpcs, snap.totalNpcs);

        if (player)
        {
            auto const itr = snap.infectedByZone.find(player->GetZoneId());
            uint32 const inZone = itr != snap.infectedByZone.end() ? itr->second : 0;
            if (inZone)
                handler->PSendSysMessage("|cffff4040Warning:|r {} infected in {}.", inZone,
                    OutbreakMgr::ZoneName(player->GetZoneId()));
            else
                handler->PSendSysMessage("No known infected in {}.", OutbreakMgr::ZoneName(player->GetZoneId()));

            if (sOutbreakMgr->IsInfected(player))
                handler->SendSysMessage("You are infected.");
            else if (sOutbreakMgr->IsImmune(player))
                handler->SendSysMessage("You are immune.");
        }

        return true;
    }

    // .outbreak start [zoneId|here]
    static bool HandleStart(ChatHandler* handler, Optional<std::string> where)
    {
        uint32 zoneId = 0;
        if (where)
        {
            if (*where == "here")
            {
                Player* player = handler->GetPlayer();
                if (!player)
                    return false;

                zoneId = player->GetZoneId();
            }
            else if (Optional<uint32> id = Acore::StringTo<uint32>(*where))
                zoneId = *id;
            else
            {
                handler->SendSysMessage("Usage: .outbreak start [zoneId|here]");
                return true;
            }
        }

        std::string error;
        if (!sOutbreakMgr->Start(zoneId, error))
        {
            handler->SendSysMessage(error);
            return true;
        }

        handler->PSendSysMessage("Outbreak started in {} ({}) for {} minutes.{}",
            OutbreakMgr::ZoneName(sOutbreakMgr->GetZone()), sOutbreakMgr->GetZone(),
            sOutbreakMgr->Config().durationMinutes,
            sOutbreakMgr->Config().testLocalOnly ? " Test mode: no world messages." : "");
        return true;
    }

    // .outbreak end: end the spreading phase as if the timer ran out
    static bool HandleEnd(ChatHandler* handler)
    {
        if (sOutbreakMgr->GetPhase() != OutbreakPhase::Spreading)
        {
            handler->SendSysMessage("No outbreak is spreading right now.");
            return true;
        }

        sOutbreakMgr->EndSpreading("");
        handler->SendSysMessage("Spreading ended. Infected players and bots stay infected until cured.");
        return true;
    }

    // .outbreak stop: end everything and cure everyone
    static bool HandleStop(ChatHandler* handler)
    {
        sOutbreakMgr->Stop();
        handler->SendSysMessage("Outbreak stopped and everyone cured.");
        return true;
    }

    static bool HandleStatus(ChatHandler* handler)
    {
        static char const* const phaseNames[] = { "Idle", "Spreading", "Aftermath" };
        OutbreakPhase const phase = sOutbreakMgr->GetPhase();
        OutbreakMgr::Counts const counts = sOutbreakMgr->CountInfected();

        handler->PSendSysMessage("Outbreak phase: {}", phaseNames[uint8(phase)]);
        if (phase == OutbreakPhase::Spreading)
        {
            int64 const left = sOutbreakMgr->GetSecondsLeft();
            handler->PSendSysMessage("Zone: {} ({}), {}m {}s of spreading left.",
                OutbreakMgr::ZoneName(sOutbreakMgr->GetZone()), sOutbreakMgr->GetZone(), left / 60, left % 60);

            std::string const patientZero = sOutbreakMgr->GetPatientZeroName();
            handler->PSendSysMessage("Patient zero: {}", patientZero.empty() ? "not yet" : patientZero);
        }

        handler->PSendSysMessage("Infected: {} players and {} bots online, {} offline.",
            counts.players, counts.bots, counts.offline);
        return true;
    }

    // .outbreak infect: infects the selected player or bot (or yourself)
    static bool HandleInfect(ChatHandler* handler)
    {
        Player* target = handler->getSelectedPlayerOrSelf();
        if (!target)
            return false;

        if (sOutbreakMgr->IsInfected(target))
        {
            handler->PSendSysMessage("{} is already infected.", target->GetName());
            return true;
        }

        sOutbreakMgr->Infect(target, false);
        handler->PSendSysMessage("{} is now infected.", target->GetName());
        return true;
    }

    // .outbreak cure [all]: cures the selected player or bot (or yourself), or everyone
    static bool HandleCure(ChatHandler* handler, Optional<std::string> all)
    {
        if (all)
        {
            if (*all != "all")
            {
                handler->SendSysMessage("Usage: .outbreak cure [all]");
                return true;
            }

            handler->PSendSysMessage("Cured {} characters.", sOutbreakMgr->CureAll());
            return true;
        }

        Player* target = handler->getSelectedPlayerOrSelf();
        if (!target)
            return false;

        if (!sOutbreakMgr->IsInfected(target))
        {
            handler->PSendSysMessage("{} is not infected.", target->GetName());
            return true;
        }

        sOutbreakMgr->Cure(target);
        handler->PSendSysMessage("{} has been cured.", target->GetName());
        return true;
    }

    // .outbreak time <minutes>: change the spreading time left
    static bool HandleTime(ChatHandler* handler, uint32 minutes)
    {
        if (sOutbreakMgr->GetPhase() != OutbreakPhase::Spreading)
        {
            handler->SendSysMessage("No outbreak is spreading right now.");
            return true;
        }

        sOutbreakMgr->SetTimeLeft(minutes);
        handler->PSendSysMessage("Spreading now ends in {} minutes.", minutes);
        return true;
    }

    // .outbreak schedule [run]: scheduler status, or one check right now (all conditions and the chance)
    static bool HandleSchedule(ChatHandler* handler, Optional<std::string> action)
    {
        if (action && *action == "run")
        {
            handler->PSendSysMessage("Schedule check: {}.", sOutbreakMgr->RunScheduleCheck());
            return true;
        }

        if (action)
        {
            handler->SendSysMessage("Usage: .outbreak schedule [run]");
            return true;
        }

        OutbreakConfig const& config = sOutbreakMgr->Config();
        OutbreakMgr::ScheduleInfo const info = sOutbreakMgr->GetScheduleInfo();
        auto const hm = [](int64 seconds)
        {
            return Acore::StringFormat("{}d {}h {}m", seconds / DAY, (seconds % DAY) / HOUR,
                (seconds % HOUR) / MINUTE);
        };

        handler->PSendSysMessage("Outbreak scheduler: {}", config.scheduleEnable ? "on" : "off");
        handler->PSendSysMessage("  Checks every {} min with {}% chance; next check in {}.",
            config.scheduleCheckMinutes, config.scheduleChance, hm(info.nextCheckSec));
        handler->PSendSysMessage("  Needs {} real player(s) online (now {}) and {} days since the last outbreak ({}).",
            config.scheduleMinRealPlayers, info.realPlayers, config.scheduleMinDaysBetween,
            info.sinceLastEndSec < 0 ? std::string("none yet") : hm(info.sinceLastEndSec) + " ago");
        if (info.blocker.empty())
            handler->SendSysMessage("  Ready: the next check rolls the chance. (.outbreak schedule run checks now)");
        else
            handler->PSendSysMessage("  Waiting: {}.", info.blocker);

        return true;
    }

    static bool HandleZones(ChatHandler* handler)
    {
        handler->PSendSysMessage("Outbreak zone pool ({} zones):", sOutbreakMgr->Zones().size());
        for (uint32 zoneId : sOutbreakMgr->Zones())
            handler->PSendSysMessage("  {} - {}", zoneId, OutbreakMgr::ZoneName(zoneId));

        return true;
    }

    // .outbreak debug on|off
    static bool HandleDebug(ChatHandler* handler, std::string mode)
    {
        if (mode != "on" && mode != "off")
        {
            handler->SendSysMessage("Usage: .outbreak debug on|off");
            return true;
        }

        sOutbreakMgr->SetDebug(mode == "on");
        handler->PSendSysMessage("Outbreak debug logging {}.", mode);
        return true;
    }
};

void AddZombieOutbreakScripts()
{
    new OutbreakWorldScript();
    new OutbreakPlayerScript();
    new OutbreakUnitScript();
    new OutbreakSpellScript();
    new OutbreakCreatureScript();
    new npc_outbreak_apothecary();
    new OutbreakCommandScript();
}
