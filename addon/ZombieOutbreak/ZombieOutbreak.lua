-- Zombie Outbreak status panel (WoW 3.3.5).
-- The server (mod-zombie-outbreak) whispers an addon message with prefix ZOMBIEOB:
--   phase|zone|secondsLeft|infectedOnline|totalOnline|infectedNpcs|totalNpcs|inYourZone|youInfected|youImmune
-- phase: 0 = none, 1 = spreading, 2 = aftermath (spreading over, infected still around)

local PREFIX = "ZOMBIEOB"

ZombieOutbreakDB = ZombieOutbreakDB or {}

local state = { phase = 0 }
local lastZoneAlert = nil

-- Panel --------------------------------------------------------------------

local frame = CreateFrame("Frame", "ZombieOutbreakFrame", UIParent)
frame:SetWidth(280)
frame:SetHeight(78)
frame:SetBackdrop({
    bgFile = "Interface\\Tooltips\\UI-Tooltip-Background",
    edgeFile = "Interface\\Tooltips\\UI-Tooltip-Border",
    tile = true, tileSize = 16, edgeSize = 14,
    insets = { left = 3, right = 3, top = 3, bottom = 3 },
})
frame:SetBackdropColor(0.05, 0.12, 0.02, 0.85)
frame:SetBackdropBorderColor(0.45, 0.9, 0.2, 1)
frame:SetMovable(true)
frame:EnableMouse(true)
frame:RegisterForDrag("LeftButton")
frame:SetScript("OnDragStart", function(self)
    if not ZombieOutbreakDB.locked then self:StartMoving() end
end)
frame:SetScript("OnDragStop", function(self)
    self:StopMovingOrSizing()
    local point, _, relPoint, x, y = self:GetPoint()
    ZombieOutbreakDB.pos = { point, relPoint, x, y }
end)
frame:Hide()

local title = frame:CreateFontString(nil, "OVERLAY", "GameFontNormalLarge")
title:SetPoint("TOP", 0, -8)

local line1 = frame:CreateFontString(nil, "OVERLAY", "GameFontHighlightSmall")
line1:SetPoint("TOP", title, "BOTTOM", 0, -4)

local line2 = frame:CreateFontString(nil, "OVERLAY", "GameFontHighlightSmall")
line2:SetPoint("TOP", line1, "BOTTOM", 0, -3)

local line3 = frame:CreateFontString(nil, "OVERLAY", "GameFontHighlightSmall")
line3:SetPoint("TOP", line2, "BOTTOM", 0, -3)

local function RestorePosition()
    frame:ClearAllPoints()
    local pos = ZombieOutbreakDB.pos
    if pos then
        frame:SetPoint(pos[1], UIParent, pos[2], pos[3], pos[4])
    else
        frame:SetPoint("TOP", UIParent, "TOP", 0, -120)
    end
end

local function FormatTime(seconds)
    if seconds <= 0 then return "ending" end
    local d = floor(seconds / 86400)
    local h = floor((seconds % 86400) / 3600)
    local m = floor((seconds % 3600) / 60)
    if d > 0 then return string.format("%dd %dh left", d, h) end
    if h > 0 then return string.format("%dh %dm left", h, m) end
    return string.format("%dm left", m)
end

local function Percent(part, total)
    if not total or total == 0 then return 0 end
    return floor(part * 100 / total + 0.5)
end

local function Refresh()
    if state.phase == 0 or ZombieOutbreakDB.hidden then
        frame:Hide()
        return
    end

    if state.phase == 1 then
        title:SetText("|cff7fff00ZOMBIE OUTBREAK|r")
        local left = state.secondsLeft - (GetTime() - state.receivedAt)
        line1:SetText(string.format("Spreading from %s  -  %s", state.zone, FormatTime(left)))
    else
        title:SetText("|cffb0b0b0Outbreak contained|r")
        line1:SetText("Grimsby sells the cure for those still infected")
    end

    line2:SetText(string.format("Infected: |cffff8040%d%%|r of players  |  |cffff8040%d%%|r of NPCs",
        Percent(state.infectedOnline, state.totalOnline), Percent(state.infectedNpcs, state.totalNpcs)))

    if state.youInfected then
        line3:SetText("|cffff4040You are infected!|r")
    elseif state.inZone > 0 then
        line3:SetText(string.format("|cffff4040%d infected in this zone|r", state.inZone))
    elseif state.youImmune then
        line3:SetText("|cff40c0ffYou are immune|r")
    else
        line3:SetText("|cff80ff80Your zone is clear|r")
    end

    frame:Show()
end

-- Messages -----------------------------------------------------------------

local function Parse(message)
    local f = {}
    for field in string.gmatch(message .. "|", "([^|]*)|") do
        f[#f + 1] = field
    end

    state.phase = tonumber(f[1]) or 0
    state.zone = f[2] or ""
    state.secondsLeft = tonumber(f[3]) or 0
    state.infectedOnline = tonumber(f[4]) or 0
    state.totalOnline = tonumber(f[5]) or 0
    state.infectedNpcs = tonumber(f[6]) or 0
    state.totalNpcs = tonumber(f[7]) or 0
    state.inZone = tonumber(f[8]) or 0
    state.youInfected = f[9] == "1"
    state.youImmune = f[10] == "1"
    state.receivedAt = GetTime()
end

local function ZoneAlert()
    local zone = GetRealZoneText()
    if state.phase ~= 0 and state.inZone > 0 and not state.youInfected then
        if lastZoneAlert ~= zone then
            lastZoneAlert = zone
            RaidNotice_AddMessage(RaidWarningFrame,
                string.format("Infection in %s! %d infected nearby.", zone, state.inZone),
                ChatTypeInfo["RAID_WARNING"])
            PlaySound("RaidWarning")
        end
    elseif state.inZone == 0 then
        lastZoneAlert = nil
    end
end

frame:RegisterEvent("CHAT_MSG_ADDON")
frame:RegisterEvent("PLAYER_LOGIN")
frame:SetScript("OnEvent", function(self, event, prefix, message)
    if event == "PLAYER_LOGIN" then
        RestorePosition()
        return
    end

    if prefix ~= PREFIX then return end
    Parse(message)
    Refresh()
    ZoneAlert()
end)

-- Keep the countdown ticking between server updates.
local elapsedSince = 0
frame:SetScript("OnUpdate", function(self, elapsed)
    elapsedSince = elapsedSince + elapsed
    if elapsedSince >= 1 then
        elapsedSince = 0
        Refresh()
    end
end)

-- /outbreak: show, hide, lock, unlock, reset -------------------------------

SLASH_ZOMBIEOUTBREAK1 = "/outbreak"
SlashCmdList["ZOMBIEOUTBREAK"] = function(msg)
    msg = string.lower(msg or "")
    if msg == "hide" then
        ZombieOutbreakDB.hidden = true
    elseif msg == "show" then
        ZombieOutbreakDB.hidden = false
    elseif msg == "lock" then
        ZombieOutbreakDB.locked = true
    elseif msg == "unlock" then
        ZombieOutbreakDB.locked = false
    elseif msg == "reset" then
        ZombieOutbreakDB.pos = nil
        RestorePosition()
    else
        DEFAULT_CHAT_FRAME:AddMessage("|cff7fff00Zombie Outbreak:|r /outbreak show | hide | lock | unlock | reset"
            .. "  (type .outbreak in chat for the full server status)")
    end
    Refresh()
end
