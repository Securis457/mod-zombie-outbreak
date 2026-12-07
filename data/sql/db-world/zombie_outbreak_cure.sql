-- Zombie Outbreak, phase 3: the Apothecary, his quest and the cure.
-- Re-applicable (DELETE + INSERT). IDs must match mod_zombie_outbreak.conf:
--   creature 601100   Apothecary Grimsby (immune, quest giver + vendor)
--   item     5438     Infected Sample (quest item)          } repurposed unused deprecated items:
--   item     2462     Apothecary's Cure (unlimited uses)    } the 3.3.5 client only shows icons and
--                                                           } "Use" for item IDs in its own Item.dbc
--                     (5438 was "OLDPlague Vials", 2462 "Deprecated Potion of Lesser Invulnerability (Fix)";
--                      neither drops, is sold, used by a quest or owned by anyone)
--   quest    30500    Replicate the Immunity (repeatable, only while the outbreak spreads)
--   npc_text 601100   greeting
--   world state 30500 = 1 while the outbreak spreads (quest available; set by the module)
--   world state 30501 = 1 once the cure is discovered (shop sells it; set by the module)

-- Apothecary Grimsby: copied from White Fang (custom gossip NPC) via a temporary table, then adjusted.
DELETE FROM `creature_template` WHERE `entry` = 601100;
DROP TEMPORARY TABLE IF EXISTS `tmp_outbreak_ct`;
CREATE TEMPORARY TABLE `tmp_outbreak_ct` SELECT * FROM `creature_template` WHERE `entry` = 601026;
UPDATE `tmp_outbreak_ct` SET
    `entry` = 601100,
    `name` = 'Apothecary Grimsby',
    `subname` = 'Plague Researcher',
    `gossip_menu_id` = 0,
    `npcflag` = 1 | 2 | 128,          -- gossip, quest giver, vendor
    `faction` = 35,
    `unit_flags` = 2,                 -- not attackable
    `flags_extra` = 2,                -- civilian
    `ScriptName` = 'npc_outbreak_apothecary';
INSERT INTO `creature_template` SELECT * FROM `tmp_outbreak_ct`;
DROP TEMPORARY TABLE `tmp_outbreak_ct`;

DELETE FROM `creature_template_model` WHERE `CreatureID` = 601100;
INSERT INTO `creature_template_model` (`CreatureID`, `Idx`, `CreatureDisplayID`, `DisplayScale`, `Probability`)
VALUES (601100, 0, 31167, 1, 1);                     -- Apothecary Hummel's model

DELETE FROM `npc_text` WHERE `ID` = 601100;
INSERT INTO `npc_text` (`ID`, `text0_0`, `Probability0`) VALUES (601100,
'The plague cannot touch me, $c. I have no idea why... yet.$B$BBring me samples of the infection and I will work out what is different about my blood. Until then, take one of my cures and throw it at anyone who has turned. It never runs dry.',
1);

-- Spawns next to the other service NPCs (Stormwind Trade District, Orgrimmar Valley of Strength).
DELETE FROM `creature` WHERE `guid` IN (8100001, 8100002);
INSERT INTO `creature` (`guid`, `id`, `map`, `spawnMask`, `phaseMask`, `position_x`, `position_y`, `position_z`, `orientation`, `spawntimesecs`)
VALUES
(8100001, 601100, 0, 1, 1, -8816.5, 632.0, 94.9, 2.72, 300),
(8100002, 601100, 1, 1, 1, 1635.5, -4379.5, 28.8, 2.53, 300);

-- Items. Custom item IDs (911000, 911001 in the first version) show as a question mark and
-- can't be used, so existing client-known items are repurposed instead.
DELETE FROM `item_template` WHERE `entry` IN (911000, 911001);

UPDATE `item_template` SET
    `name` = 'Infected Sample',
    `description` = 'Still twitching. Apothecary Grimsby wants these.',
    `class` = 12, `subclass` = 0,     -- quest item
    `displayid` = 3788,               -- INV_Potion_19 (the client uses its own copy anyway)
    `Quality` = 1, `bonding` = 4, `Flags` = 0,
    `stackable` = 20, `maxcount` = 0,
    `BuyPrice` = 0, `SellPrice` = 0,
    `ItemLevel` = 1, `RequiredLevel` = 0,
    `spellid_1` = 0, `spelltrigger_1` = 0, `spellcharges_1` = 0,
    `startquest` = 0
WHERE `entry` = 5438;

UPDATE `item_template` SET
    `name` = 'Apothecary\'s Cure',
    `description` = 'Throw at an infected player to cure them. Never runs dry.',
    `class` = 0, `subclass` = 1,      -- potion, but never consumed (charges 0)
    `displayid` = 1805,               -- INV_Potion_01
    `Quality` = 2, `bonding` = 1, `Flags` = 0,  -- soulbound: can't be traded, mailed or auctioned
    `stackable` = 1, `maxcount` = 0,
    `BuyPrice` = 10000, `SellPrice` = 0,  -- 1 gold
    `ItemLevel` = 1, `RequiredLevel` = 0,
    `RequiredSkill` = 0, `RequiredSkillRank` = 0,
    `spellid_1` = 48309,              -- "Cure Infection" (does nothing itself; the module cures)
    `spelltrigger_1` = 0,             -- on use
    `spellcharges_1` = 0,             -- 0 = unlimited uses
    `spellcooldown_1` = 5000,
    `spellcategory_1` = 0, `spellcategorycooldown_1` = -1,
    `spellid_2` = 0, `spellid_3` = 0
WHERE `entry` = 2462;

DELETE FROM `npc_vendor` WHERE `entry` = 601100;
INSERT INTO `npc_vendor` (`entry`, `slot`, `item`, `maxcount`, `incrtime`, `ExtendedCost`) VALUES (601100, 0, 2462, 0, 0, 0);

-- The shop only sells the cure once it has been discovered (world state 30501 = 1).
DELETE FROM `conditions` WHERE `SourceTypeOrReferenceId` = 23 AND `SourceGroup` = 601100;
INSERT INTO `conditions` (`SourceTypeOrReferenceId`, `SourceGroup`, `SourceEntry`, `ConditionTypeOrReference`,
    `ConditionValue1`, `ConditionValue2`, `Comment`)
VALUES (23, 601100, 2462, 11, 30501, 1, 'Apothecary Grimsby sells the cure only after it has been discovered');

-- Quest: Replicate the Immunity.
DELETE FROM `quest_template` WHERE `ID` = 30500;
INSERT INTO `quest_template` (`ID`, `QuestType`, `QuestLevel`, `MinLevel`, `QuestSortID`, `Flags`,
    `RewardItem1`, `RewardAmount1`, `RequiredItemId1`, `RequiredItemCount1`, `AllowableRaces`,
    `LogTitle`, `LogDescription`, `QuestDescription`, `QuestCompletionLog`)
VALUES (30500, 2, -1, 1, 0, 8,        -- 8 = sharable
    2462, 1, 5438, 5, 0,
    'Replicate the Immunity',
    'Slay infected players in the world and bring 5 of their Infected Samples to Apothecary Grimsby in Stormwind or Orgrimmar.',
    'Whatever spared me lives in my blood, $n. With enough samples of the plague I can find it and put it in yours.$B$BTake them from the infected adventurers you put down. Bring me five and I will make you as immune as I am. Do it fast enough and we stop this outbreak in its tracks.',
    'Return to Apothecary Grimsby.');

DELETE FROM `quest_template_addon` WHERE `ID` = 30500;
INSERT INTO `quest_template_addon` (`ID`, `SpecialFlags`) VALUES (30500, 1);       -- repeatable

DELETE FROM `quest_request_items` WHERE `ID` = 30500;
INSERT INTO `quest_request_items` (`ID`, `CompletionText`) VALUES (30500, 'Samples? Quickly, hand them over.');

DELETE FROM `quest_offer_reward` WHERE `ID` = 30500;
INSERT INTO `quest_offer_reward` (`ID`, `RewardText`) VALUES (30500,
'Yes... yes! There it is. Hold still, this will sting.$B$BYou are immune now, $n, for as long as this outbreak lasts. Take a cure as well, and go help the others.');

DELETE FROM `creature_queststarter` WHERE `quest` = 30500;
INSERT INTO `creature_queststarter` (`id`, `quest`) VALUES (601100, 30500);
DELETE FROM `creature_questender` WHERE `quest` = 30500;
INSERT INTO `creature_questender` (`id`, `quest`) VALUES (601100, 30500);

-- Only offered while the outbreak is spreading (world state 30500 = 1).
DELETE FROM `conditions` WHERE `SourceTypeOrReferenceId` = 19 AND `SourceEntry` = 30500;
INSERT INTO `conditions` (`SourceTypeOrReferenceId`, `SourceGroup`, `SourceEntry`, `ConditionTypeOrReference`,
    `ConditionValue1`, `ConditionValue2`, `Comment`)
VALUES (19, 0, 30500, 11, 30500, 1, 'Replicate the Immunity: only while a zombie outbreak is spreading');
