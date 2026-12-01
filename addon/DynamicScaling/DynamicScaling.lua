-- Dynamic Scaling (WoW 3.3.5)
-- Talks to mod-dynamic-scaling with addon whispers to yourself (prefix DSCALE).
-- On login it asks which leveling experience you want (No Scaling, Simple or Advanced). If the server doesn't
-- answer within 10 seconds of logging in, the addon turns itself off until the next login.
-- /dscale          show or hide the window (your choice, and the creatures around you in each mode)
-- /dscale choose   show the choice again

local PREFIX = "DSCALE"
local ADDON_VERSION = 3   -- must match DS_ADDON_VERSION in the module (src/DynamicScalingAddon.cpp)
local serverVersion      -- what the module expects, from its "V" reply
local ROWS = 12
local ROW_HEIGHT = 20
local MODE_NAMES = { [0] = "No Scaling", [1] = "Simple", [2] = "Advanced" }

local state = {
    mode = nil,          -- 0 off, 1 Simple, 2 Advanced
    canChoose = false,
    offLevels = 5,
    simpleTrail = 3,
    advancedTrail = 2,
    zoneScaled = false,
    advancedMin = 0,
    advancedMax = 0,
    instance = false,
}
local near = {}          -- { entry, name, own, simple, advanced, now, count }
local incoming = {}
local newCharacter = false
local askPending = false
local available = nil    -- nil: still asking the server, true: the module answered, false: it didn't

-- The server can open the Dungeon Finder before the client's SHOW_LFD_LEVEL (15). The Blizzard global is not written
-- (Blizzard's micro button and ToggleLFDParentFrame read it, and a value set by addon code taints them): post-hooks
-- enable the micro button and open the frame between the server's level and SHOW_LFD_LEVEL.
local lfdLevel = 0
local function lfdEarly()
    local level = UnitLevel("player")
    return lfdLevel > 0 and SHOW_LFD_LEVEL and lfdLevel < SHOW_LFD_LEVEL and level >= lfdLevel and level < SHOW_LFD_LEVEL
end
if UpdateMicroButtons then
    hooksecurefunc("UpdateMicroButtons", function()
        if lfdEarly() and LFDMicroButton and LFDParentFrame and not LFDParentFrame:IsShown() then
            LFDMicroButton:Enable()
            LFDMicroButton:SetButtonState("NORMAL")
        end
    end)
end
if ToggleLFDParentFrame then
    hooksecurefunc("ToggleLFDParentFrame", function()
        if not lfdEarly() or not LFDParentFrame then return end   -- at SHOW_LFD_LEVEL the client toggled it itself
        if LFDParentFrame:IsShown() then HideUIPanel(LFDParentFrame) else ShowUIPanel(LFDParentFrame) end
    end)
end
local replyTimeout       -- seconds left for the first answer
local minimapButton, optionsPanel

local function Send(body)
    if available == false then return end
    SendAddonMessage(PREFIX, body, "WHISPER", UnitName("player"))
end

local function Print(text)
    DEFAULT_CHAT_FRAME:AddMessage("|cff4CFF00[Dynamic Scaling]|r " .. text)
end

local function Split(text)
    local out = {}
    for piece in string.gmatch(text .. "\t", "(.-)\t") do
        table.insert(out, piece)
    end
    return out
end

local function Backdrop(frame)
    frame:SetBackdrop({
        bgFile = "Interface\\DialogFrame\\UI-DialogBox-Background",
        edgeFile = "Interface\\DialogFrame\\UI-DialogBox-Border",
        tile = true, tileSize = 32, edgeSize = 32,
        insets = { left = 11, right = 12, top = 12, bottom = 11 },
    })
end

local function MakeMovable(frame)
    frame:SetMovable(true)
    frame:EnableMouse(true)
    frame:RegisterForDrag("LeftButton")
    frame:SetScript("OnDragStart", frame.StartMoving)
    frame:SetScript("OnDragStop", frame.StopMovingOrSizing)
end

-- ---------------------------------------------------------------- choice window

local chooser = CreateFrame("Frame", "DynamicScalingChooser", UIParent)
chooser:SetWidth(660); chooser:SetHeight(330)
chooser:SetPoint("CENTER", 0, 60)
chooser:SetFrameStrata("DIALOG")
chooser:SetToplevel(true)
Backdrop(chooser)
MakeMovable(chooser)
chooser:Hide()
tinsert(UISpecialFrames, "DynamicScalingChooser")

-- The Temucraft interface's first-login queue (TemucraftFirstLogin, in its FrameXML): the login prompts open one at a
-- time (starting zone, then this choice, then the tutorial). Without it the choice opens at once, as before.
local FIRST_LOGIN = "DynamicScaling"
local function FirstLoginQueue() return type(TemucraftFirstLogin) == "table" and TemucraftFirstLogin.Add and TemucraftFirstLogin end
local function FirstLoginDone()
    local queue = FirstLoginQueue()
    if queue then queue:Done(FIRST_LOGIN) end
end
local function AskAtLogin()
    local queue = FirstLoginQueue()
    if queue then
        queue:Add(FIRST_LOGIN, function() chooser:Show() end, function() return chooser:IsShown() end)
    else
        chooser:Show()
    end
end
do
    local queue = FirstLoginQueue()
    if queue then queue:Expect(FIRST_LOGIN) end   -- until the server answers (or the addon turns itself off)
end
chooser:SetScript("OnHide", FirstLoginDone)

local chooserTitle = chooser:CreateFontString(nil, "OVERLAY", "GameFontNormalLarge")
chooserTitle:SetPoint("TOP", 0, -20)
chooserTitle:SetText("Choose your leveling experience!")

local chooserSub = chooser:CreateFontString(nil, "OVERLAY", "GameFontHighlight")
chooserSub:SetPoint("TOP", chooserTitle, "BOTTOM", 0, -6)
chooserSub:SetText("You can change this at any time with /dscale.")

local chooserClose = CreateFrame("Button", nil, chooser, "UIPanelCloseButton")
chooserClose:SetPoint("TOPRIGHT", -6, -6)

local options = {}
local function OptionText(mode)
    if mode == 0 then
        local text = "Creatures keep their own levels."
        if state.offLevels and state.offLevels > 0 then
            text = text .. "\n\nCreatures " .. state.offLevels ..
                " or more levels below you give no quest items or progress!"
        end
        return text
    elseif mode == 1 then
        return "Creatures in the open world trail " .. state.simpleTrail ..
            " levels behind you, in any zone, and always give experience."
    end
    return "Creatures trail " .. state.advancedTrail ..
        " levels behind you, but stay inside each zone's level range."
end

for i, mode in ipairs({ 1, 2, 0 }) do
    local option = CreateFrame("Button", nil, chooser)
    option:SetWidth(196); option:SetHeight(190)
    option:SetPoint("TOPLEFT", 22 + (i - 1) * 208, -62)
    option:SetBackdrop({
        bgFile = "Interface\\Tooltips\\UI-Tooltip-Background",
        edgeFile = "Interface\\Tooltips\\UI-Tooltip-Border",
        tile = true, tileSize = 16, edgeSize = 16,
        insets = { left = 4, right = 4, top = 4, bottom = 4 },
    })
    option:SetBackdropColor(0, 0, 0, 0.6)
    option:SetHighlightTexture("Interface\\QuestFrame\\UI-QuestTitleHighlight", "ADD")

    option.name = option:CreateFontString(nil, "OVERLAY", "GameFontNormalLarge")
    option.name:SetPoint("TOP", 0, -14)
    option.name:SetText(MODE_NAMES[mode])

    option.current = option:CreateFontString(nil, "OVERLAY", "GameFontGreenSmall")
    option.current:SetPoint("TOP", option.name, "BOTTOM", 0, -2)
    option.current:SetText("(current)")

    option.text = option:CreateFontString(nil, "OVERLAY", "GameFontHighlightSmall")
    option.text:SetPoint("TOPLEFT", 12, -52)
    option.text:SetPoint("BOTTOMRIGHT", -12, 12)
    option.text:SetJustifyH("CENTER")
    option.text:SetJustifyV("TOP")

    option.mode = mode
    option:SetScript("OnClick", function(self)
        if not state.canChoose then
            Print("Scaling can't be changed on this server.")
            return
        end
        Send("SET\t" .. self.mode)
        chooser:Hide()
    end)
    options[mode] = option
end

local function MakeCheck(name, label, y)
    local check = CreateFrame("CheckButton", name, chooser, "UICheckButtonTemplate")
    check:SetWidth(24); check:SetHeight(24)
    check:SetPoint("BOTTOMLEFT", 24, y)
    _G[name .. "Text"]:SetText(label)
    return check
end

local dontAsk = MakeCheck("DynamicScalingDontAsk", "Do not ask again on next login", 40)
local dontAskNew = MakeCheck("DynamicScalingDontAskNew", "Do not ask on new characters", 16)
dontAsk:SetScript("OnClick", function(self) DynamicScalingCharDB.dontAsk = self:GetChecked() and true or false end)
dontAskNew:SetScript("OnClick", function(self) DynamicScalingDB.dontAskNew = self:GetChecked() and true or false end)

local function UpdateChooser()
    for mode, option in pairs(options) do
        option.text:SetText(OptionText(mode))
        if state.mode == mode then
            option.current:Show()
            option:SetBackdropBorderColor(0.3, 1, 0.3)
        else
            option.current:Hide()
            option:SetBackdropBorderColor(0.6, 0.6, 0.6)
        end
    end
    dontAsk:SetChecked(DynamicScalingCharDB.dontAsk)
    dontAskNew:SetChecked(DynamicScalingDB.dontAskNew)
end

chooser:SetScript("OnShow", UpdateChooser)

-- ---------------------------------------------------------------- main window

local frame = CreateFrame("Frame", "DynamicScalingFrame", UIParent)
frame:SetWidth(520); frame:SetHeight(400)
frame:SetPoint("CENTER")
Backdrop(frame)
MakeMovable(frame)
frame:Hide()
tinsert(UISpecialFrames, "DynamicScalingFrame")

local title = frame:CreateFontString(nil, "OVERLAY", "GameFontNormalLarge")
title:SetPoint("TOP", 0, -18)
title:SetText("Dynamic Scaling")

local close = CreateFrame("Button", nil, frame, "UIPanelCloseButton")
close:SetPoint("TOPRIGHT", -6, -6)

local modeText = frame:CreateFontString(nil, "OVERLAY", "GameFontHighlight")
modeText:SetPoint("TOPLEFT", 24, -48)

local zoneText = frame:CreateFontString(nil, "OVERLAY", "GameFontHighlightSmall")
zoneText:SetPoint("TOPLEFT", modeText, "BOTTOMLEFT", 0, -6)

local change = CreateFrame("Button", nil, frame, "UIPanelButtonTemplate")
change:SetWidth(90); change:SetHeight(22)
change:SetPoint("TOPRIGHT", -24, -44)
change:SetText("Change")
change:SetScript("OnClick", function() chooser:Show() end)

local refresh = CreateFrame("Button", nil, frame, "UIPanelButtonTemplate")
refresh:SetWidth(90); refresh:SetHeight(22)
refresh:SetPoint("TOPRIGHT", change, "BOTTOMRIGHT", 0, -4)
refresh:SetText("Refresh")
refresh:SetScript("OnClick", function() Send("NEAR") end)

local COLUMNS = {
    { "Creature", 24, 200, "LEFT" },
    { "Default", 230, 60, "CENTER" },
    { "Simple", 292, 60, "CENTER" },
    { "Advanced", 354, 66, "CENTER" },
    { "Now", 422, 50, "CENTER" },
}

for _, column in ipairs(COLUMNS) do
    local header = frame:CreateFontString(nil, "OVERLAY", "GameFontNormal")
    header:SetPoint("TOPLEFT", column[2], -104)
    header:SetWidth(column[3])
    header:SetJustifyH(column[4])
    header:SetText(column[1])
end

local rows = {}
for i = 1, ROWS do
    local row = {}
    for c, column in ipairs(COLUMNS) do
        local text = frame:CreateFontString(nil, "OVERLAY", "GameFontHighlightSmall")
        text:SetPoint("TOPLEFT", column[2], -104 - i * ROW_HEIGHT)
        text:SetWidth(column[3])
        text:SetJustifyH(column[4])
        row[c] = text
    end
    rows[i] = row
end

local empty = frame:CreateFontString(nil, "OVERLAY", "GameFontDisableSmall")
empty:SetPoint("TOP", 0, -150)

local scroll = CreateFrame("ScrollFrame", "DynamicScalingScroll", frame, "FauxScrollFrameTemplate")
scroll:SetPoint("TOPLEFT", 20, -120)
scroll:SetPoint("BOTTOMRIGHT", -40, 30)

local function LevelText(level, highlight)
    local text = (level and level > 0) and tostring(level) or "-"
    if highlight then return "|cff4CFF00" .. text .. "|r" end
    return text
end

local function UpdateRows()
    FauxScrollFrame_Update(scroll, #near, ROWS, ROW_HEIGHT)
    local offset = FauxScrollFrame_GetOffset(scroll)
    for i = 1, ROWS do
        local line = near[i + offset]
        local row = rows[i]
        if line then
            local name = line.name
            if line.count > 1 then name = name .. " (x" .. line.count .. ")" end
            row[1]:SetText(name)
            row[2]:SetText(LevelText(line.own, state.mode == 0))
            row[3]:SetText(LevelText(line.simple, state.mode == 1))
            row[4]:SetText(LevelText(line.advanced, state.mode == 2))
            row[5]:SetText(LevelText(line.now))
        else
            for c = 1, #COLUMNS do row[c]:SetText("") end
        end
    end
    if #near == 0 then
        empty:SetText(state.instance and "Instances use the instance settings." or "No creatures around you.")
    else
        empty:SetText("")
    end
end

scroll:SetScript("OnVerticalScroll", function(self, offset)
    FauxScrollFrame_OnVerticalScroll(self, offset, ROW_HEIGHT, UpdateRows)
end)

local function UpdateFrame()
    modeText:SetText("Your choice: |cff4CFF00" .. (MODE_NAMES[state.mode] or "?") .. "|r")
    if state.instance then
        zoneText:SetText("In an instance: the instance settings apply.")
    elseif state.zoneScaled then
        zoneText:SetText("This place scales. Advanced range: " .. state.advancedMin .. "-" .. state.advancedMax ..
            ". \"-\" means not scaled.")
    else
        zoneText:SetText("This place doesn't scale.")
    end
    if state.canChoose then change:Enable() else change:Disable() end
    UpdateRows()
end

frame:SetScript("OnShow", function()
    Send("HELLO\t" .. ADDON_VERSION)
    Send("NEAR")
    UpdateFrame()
end)

-- ---------------------------------------------------------------- messages

local function ShouldAsk()
    if not state.canChoose then return false end
    if DynamicScalingCharDB.dontAsk then return false end
    if newCharacter and DynamicScalingDB.dontAskNew then return false end
    return true
end

local Disable


-- Version check: the server tells us the addon version it expects ("V"). If ours differs, say so once per login in
-- a popup with the download link (WoW can't open links, so it's in a box to copy). The releases are tagged v<version>.
local RELEASES_URL = "https://github.com/TheSCREWEDSoftware/mod-dynamic-scaling/releases"
local versionWarned
local function CheckVersion()
    if versionWarned or not serverVersion or serverVersion == ADDON_VERSION then return end
    versionWarned = true
    local older = ADDON_VERSION < serverVersion
    local url = older and (RELEASES_URL .. "/tag/v" .. serverVersion) or RELEASES_URL
    local text
    if older then
        text = "Dynamic Scaling is out of date: you have version " .. ADDON_VERSION ..
            ", this server uses version " .. serverVersion .. ".\n\nDownload version " .. serverVersion ..
            " (select the link and press Ctrl+C):"
    else
        text = "This server runs an older version of the module than your Dynamic Scaling addon (server " ..
            serverVersion .. ", addon " .. ADDON_VERSION .. "). Ask the server's admin to update it, or use " ..
            "addon version " .. serverVersion .. " from the releases:"
    end
    Print(text:gsub("\n\n", " ") .. " " .. url)
    StaticPopupDialogs["DSCALE_VERSION"] = {
        text = text, button1 = OKAY, hasEditBox = 1, timeout = 0, whileDead = true, hideOnEscape = true,
        OnShow = function(self)
            local box = _G[self:GetName() .. "EditBox"]
            box:SetWidth(330)
            box:SetText(url)
            box:HighlightText()
            box:SetFocus()
        end,
        EditBoxOnEnterPressed = function(self) self:GetParent():Hide() end,
        EditBoxOnEscapePressed = function(self) self:GetParent():Hide() end,
        -- Keep the link intact if the box is typed in
        EditBoxOnTextChanged = function(self)
            if self:GetText() ~= url then self:SetText(url); self:HighlightText() end
        end,
    }
    StaticPopup_Show("DSCALE_VERSION")
end

local function OnMessage(message)
    local parts = Split(message)
    local kind = parts[1]
    if available == false then return end
    available = true
    if kind == "M" then
        state.mode = tonumber(parts[2])
        state.canChoose = parts[3] == "1"
        state.offLevels = tonumber(parts[4]) or 0
        state.simpleTrail = tonumber(parts[5]) or 3
        state.advancedTrail = tonumber(parts[6]) or 2
        -- The server lets the Dungeon Finder open sooner than the client's own level (SHOW_LFD_LEVEL, 15)
        local level = tonumber(parts[7]) or 0
        if level ~= lfdLevel then
            lfdLevel = level
            if UpdateMicroButtons then UpdateMicroButtons() end
        end
    elseif kind == "Z" then
        state.zoneScaled = parts[4] == "1"
        state.advancedMin = tonumber(parts[5]) or 0
        state.advancedMax = tonumber(parts[6]) or 0
        state.instance = parts[7] == "1"
    elseif kind == "N" then
        table.insert(incoming, {
            entry = tonumber(parts[2]), name = parts[3], own = tonumber(parts[4]), simple = tonumber(parts[5]),
            advanced = tonumber(parts[6]), now = tonumber(parts[7]), count = tonumber(parts[8]) or 1,
        })
    elseif kind == "E" then
        if parts[2] == "NEAR" then
            near = incoming
            incoming = {}
        elseif parts[2] == "HELLO" and askPending then
            askPending = false
            if ShouldAsk() then AskAtLogin() else FirstLoginDone() end
        elseif parts[2] == "SET" then
            Print("Your scaling is now " .. (MODE_NAMES[state.mode] or "?") .. ".")
            if frame:IsShown() then Send("NEAR") end
        end
        if chooser:IsShown() then UpdateChooser() end
        if frame:IsShown() then UpdateFrame() end
    elseif kind == "V" then
        serverVersion = tonumber(parts[2])
        CheckVersion()
    elseif kind == "X" then
        Print(parts[2] or "")
        if parts[2] and parts[2]:find("off on this server") then Disable() end
    end
end

local events = CreateFrame("Frame")

-- No module on this server (or it's off): stay quiet until the next login
Disable = function()
    available = false
    askPending = false
    replyTimeout = nil
    chooser:Hide()
    FirstLoginDone()
    frame:Hide()
    if minimapButton then minimapButton:Hide() end
    events:UnregisterEvent("CHAT_MSG_ADDON")
end
events:RegisterEvent("ADDON_LOADED")
events:RegisterEvent("PLAYER_LOGIN")
events:RegisterEvent("CHAT_MSG_ADDON")

local loginDelay
events:SetScript("OnEvent", function(self, event, arg1, message, channel, sender)
    if event == "CHAT_MSG_ADDON" then
        if arg1 == PREFIX and channel == "WHISPER" and sender == UnitName("player") then
            OnMessage(message)
        end
    elseif event == "ADDON_LOADED" and arg1 == "DynamicScaling" then
        DynamicScalingDB = DynamicScalingDB or {}
        if not DynamicScalingCharDB then
            newCharacter = true
            DynamicScalingCharDB = {}
        end
    elseif event == "PLAYER_LOGIN" then
        loginDelay = 3 -- seconds, so the server has finished logging us in
    end
end)

events:SetScript("OnUpdate", function(self, elapsed)
    if loginDelay then
        loginDelay = loginDelay - elapsed
        if loginDelay <= 0 then
            loginDelay = nil
            askPending = true
            replyTimeout = 10
            Send("HELLO\t" .. ADDON_VERSION)
        end
    elseif replyTimeout then
        if available then
            replyTimeout = nil
            return
        end
        replyTimeout = replyTimeout - elapsed
        if replyTimeout <= 0 then
            Disable()
            Print("This server doesn't run the Dynamic Scaling module, so the addon is off until your next login.")
        end
    end
end)

SLASH_DSCALE1 = "/dscale"
SLASH_DSCALE2 = "/scaling"
SlashCmdList["DSCALE"] = function(arg)
    arg = arg and arg:gsub("^%s+", ""):gsub("%s+$", ""):lower() or ""
    if available == false then
        Print("Not available: this server doesn't run the Dynamic Scaling module.")
        return
    elseif available == nil then
        Print("Still waiting for the server to answer, try again in a few seconds.")
        return
    end
    if arg == "choose" then
        Send("HELLO\t" .. ADDON_VERSION)
        chooser:Show()
    elseif frame:IsShown() then
        frame:Hide()
    else
        frame:Show()
    end
end

local UI_NAME = "DynamicScaling"
local UI_TITLE = "Dynamic Scaling"
local UI_ICON = "Interface\\Icons\\Spell_Nature_TimeStop"
local UI_DEFAULT_ANGLE = 225
local UI_CLICK_TEXT = "open the scaling window"
local UI_HELP = "Choose your leveling experience on servers with mod-dynamic-scaling (No Scaling, Simple or " ..
    "Advanced), and see what the creatures around you would be in each.\n\n/dscale - show or hide the window\n" ..
    "/dscale choose - show the choice again"
local function UI_DB()
    DynamicScalingDB = DynamicScalingDB or {}
    return DynamicScalingDB
end
local function UI_STATUS()
    if available then
        local versionText = "Addon version " .. ADDON_VERSION .. "."
        if serverVersion and serverVersion ~= ADDON_VERSION then
            versionText = "|cffFF6060Addon version " .. ADDON_VERSION .. ", the server expects " .. serverVersion ..
                ": update the addon.|r"
        end
        return "|cff4CFF00Connected.|r Your scaling: " .. (MODE_NAMES[state.mode] or "?") .. ". " .. versionText
    end
    if available == false then
        return "|cffFF6060Not available:|r this server doesn't run the Dynamic Scaling module (off until your next " ..
            "login)."
    end
    return "Waiting for the server to answer..."
end
local function UI_TOGGLE() SlashCmdList["DSCALE"]("") end

-- ---------------------------------------------------------------- minimap button and Interface > AddOns panel

local function PlaceMinimapButton()
    local angle = math.rad(UI_DB().minimapAngle or UI_DEFAULT_ANGLE)
    minimapButton:ClearAllPoints()
    minimapButton:SetPoint("CENTER", Minimap, "CENTER", math.cos(angle) * 80, math.sin(angle) * 80)
end

local function UpdateMinimapButton()
    if not minimapButton then return end
    if available == false or UI_DB().hideMinimap then minimapButton:Hide() else minimapButton:Show() end
end

local function CreateMinimapButton()
    minimapButton = CreateFrame("Button", UI_NAME .. "MinimapButton", Minimap)
    minimapButton:SetWidth(31); minimapButton:SetHeight(31)
    minimapButton:SetFrameStrata("MEDIUM")
    minimapButton:SetFrameLevel(8)
    minimapButton:RegisterForClicks("LeftButtonUp", "RightButtonUp")
    minimapButton:RegisterForDrag("LeftButton")
    minimapButton:SetHighlightTexture("Interface\\Minimap\\UI-Minimap-ZoomButton-Highlight")

    local background = minimapButton:CreateTexture(nil, "BACKGROUND")
    background:SetWidth(20); background:SetHeight(20)
    background:SetTexture("Interface\\Minimap\\UI-Minimap-Background")
    background:SetPoint("TOPLEFT", 7, -5)
    local icon = minimapButton:CreateTexture(nil, "ARTWORK")
    icon:SetWidth(17); icon:SetHeight(17)
    icon:SetTexture(UI_ICON)
    icon:SetPoint("TOPLEFT", 7, -6)
    local border = minimapButton:CreateTexture(nil, "OVERLAY")
    border:SetWidth(53); border:SetHeight(53)
    border:SetTexture("Interface\\Minimap\\MiniMap-TrackingBorder")
    border:SetPoint("TOPLEFT")

    -- Drag it around the minimap
    minimapButton:SetScript("OnDragStart", function(self)
        self:SetScript("OnUpdate", function()
            local mx, my = Minimap:GetCenter()
            local x, y = GetCursorPosition()
            local scale = Minimap:GetEffectiveScale()
            UI_DB().minimapAngle = math.deg(math.atan2(y / scale - my, x / scale - mx))
            PlaceMinimapButton()
        end)
    end)
    minimapButton:SetScript("OnDragStop", function(self) self:SetScript("OnUpdate", nil) end)
    minimapButton:SetScript("OnClick", function(self, button)
        if button == "RightButton" then
            InterfaceOptionsFrame_OpenToCategory(optionsPanel)
        else
            UI_TOGGLE()
        end
    end)
    minimapButton:SetScript("OnEnter", function(self)
        GameTooltip:SetOwner(self, "ANCHOR_LEFT")
        GameTooltip:AddLine(UI_TITLE)
        GameTooltip:AddLine(UI_STATUS(), 1, 1, 1, true)
        GameTooltip:AddLine("Left-click: " .. UI_CLICK_TEXT, 0.6, 0.8, 1)
        GameTooltip:AddLine("Right-click: options. Drag: move this button.", 0.6, 0.8, 1)
        GameTooltip:Show()
    end)
    minimapButton:SetScript("OnLeave", function() GameTooltip:Hide() end)

    PlaceMinimapButton()
    UpdateMinimapButton()
end

optionsPanel = CreateFrame("Frame", UI_NAME .. "Options", UIParent)
optionsPanel.name = UI_TITLE
optionsPanel:Hide()

local optionsTitle = optionsPanel:CreateFontString(nil, "ARTWORK", "GameFontNormalLarge")
optionsTitle:SetPoint("TOPLEFT", 16, -16)
optionsTitle:SetText(UI_TITLE)

local optionsText = optionsPanel:CreateFontString(nil, "ARTWORK", "GameFontHighlightSmall")
optionsText:SetPoint("TOPLEFT", optionsTitle, "BOTTOMLEFT", 0, -8)
optionsText:SetPoint("RIGHT", optionsPanel, "RIGHT", -16, 0)   -- wraps inside the Interface Options page
optionsText:SetJustifyH("LEFT")

local optionsStatus = optionsPanel:CreateFontString(nil, "ARTWORK", "GameFontNormal")
optionsStatus:SetPoint("TOPLEFT", optionsText, "BOTTOMLEFT", 0, -12)
optionsStatus:SetPoint("RIGHT", optionsPanel, "RIGHT", -16, 0)   -- wraps inside the Interface Options page
optionsStatus:SetJustifyH("LEFT")

local minimapCheck = CreateFrame("CheckButton", UI_NAME .. "MinimapCheck", optionsPanel,
    "InterfaceOptionsCheckButtonTemplate")
minimapCheck:SetPoint("TOPLEFT", optionsStatus, "BOTTOMLEFT", -2, -12)
_G[UI_NAME .. "MinimapCheckText"]:SetText("Show the minimap button")
minimapCheck:SetScript("OnClick", function(self)
    UI_DB().hideMinimap = not self:GetChecked()
    UpdateMinimapButton()
end)

local openButton = CreateFrame("Button", nil, optionsPanel, "UIPanelButtonTemplate")
openButton:SetWidth(160); openButton:SetHeight(22)
openButton:SetPoint("TOPLEFT", minimapCheck, "BOTTOMLEFT", 2, -12)
openButton:SetText(UI_CLICK_TEXT:sub(1, 1):upper() .. UI_CLICK_TEXT:sub(2))
openButton:SetScript("OnClick", function()
    InterfaceOptionsFrame:Hide()
    UI_TOGGLE()
end)

optionsPanel:SetScript("OnShow", function()
    optionsText:SetText(UI_HELP)
    optionsStatus:SetText(UI_STATUS())
    minimapCheck:SetChecked(not UI_DB().hideMinimap)
    if available then openButton:Enable() else openButton:Disable() end
end)

InterfaceOptions_AddCategory(optionsPanel)

local uiEvents = CreateFrame("Frame")
uiEvents:RegisterEvent("PLAYER_LOGIN")
uiEvents:SetScript("OnEvent", CreateMinimapButton)
