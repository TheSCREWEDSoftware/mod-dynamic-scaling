/*
 * mod-dynamic-scaling: server side of the DynamicScaling addon (addon/DynamicScaling).
 *
 * The addon whispers to the player themself with the prefix DSCALE:
 *   client -> server  "HELLO\t<version>"  your choice and the place you are in (older addons send no version)
 *                     "SET\t<0|1|2>"     choose Off / Simple / Advanced
 *                     "NEAR"             creatures around you, with their levels in each mode
 *   server -> client  "M\t<mode>\t<can choose 0/1>\t<off quest credit levels>\t<simple trail>\t<advanced trail>\t
 *                      <Dungeon Finder level, 0 = the client's own>"
 *                     "Z\t<zone>\t<area>\t<scaled 0/1>\t<advanced min>\t<advanced max>\t<instance 0/1>"
 *                     "N\t<entry>\t<name>\t<own>\t<simple>\t<advanced>\t<now>\t<count>"  (0 = not scaled there)
 *                     "E\t<request>\t<count>"  end of a reply;  "X\t<error>"
 *                     "V\t<version>"   the addon version this module expects (sent on HELLO)
 *
 * DS_ADDON_VERSION goes up whenever the addon and this file change together; the addon's ADDON_VERSION
 * (addon/DynamicScaling/DynamicScaling.lua) must match it.
 */

#include "DynamicScaling.h"

#include "Cell.h"
#include "CellImpl.h"
#include "Chat.h"
#include "Creature.h"
#include "GridNotifiers.h"
#include "GridNotifiersImpl.h"
#include "Map.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "StringFormat.h"
#include "TemucraftSettingsRegistry.h"
#include "WorldPacket.h"

#include <algorithm>
#include <map>
#include <vector>

namespace
{
    constexpr char const* ADDON_PREFIX = "DSCALE";
    constexpr uint32 DS_ADDON_VERSION = 3;
    constexpr std::size_t NEAR_LIMIT = 40;

    void Send(Player* player, std::string const& body)
    {
        std::string text = std::string(ADDON_PREFIX) + "\t" + body;
        if (text.size() > 254)
            text.resize(254);

        WorldPacket data;
        ChatHandler::BuildChatPacket(data, CHAT_MSG_WHISPER, LANG_ADDON, player, player, text);
        player->SendDirectMessage(&data);
    }

    std::string Clean(std::string text)
    {
        std::replace(text.begin(), text.end(), '\t', ' ');
        return text;
    }

    void SendMode(Player* player)
    {
        DSConfig const& config = sDynamicScaling->Config();
        Send(player, Acore::StringFormat("M\t{}\t{}\t{}\t{}\t{}\t{}", uint32(sDynamicScaling->GetPlayerMode(player)),
            config.playerToggle ? 1 : 0, config.offQuestCreditLevels, config.worldSimpleTrail,
            config.worldTrailLevels, config.enable && config.instanceEnable ? config.lfgUILevel : 0));
    }

    void SendZone(Player* player)
    {
        Map* map = player->GetMap();
        ZoneSettings settings;
        bool scaled = !map->Instanceable() && sDynamicScaling->GetZoneSettings(player->GetMapId(),
            player->GetZoneId(), player->GetAreaId(), settings, ScalingMode::Advanced, player);
        Send(player, Acore::StringFormat("Z\t{}\t{}\t{}\t{}\t{}\t{}", player->GetZoneId(), player->GetAreaId(),
            scaled ? 1 : 0, settings.levelMin, settings.levelMax, map->Instanceable() ? 1 : 0));
    }

    void SendNear(Player* player)
    {
        Map* map = player->GetMap();
        if (map->Instanceable())
        {
            Send(player, "X\tInstances use the instance settings, not your open world choice.");
            Send(player, "E\tNEAR\t0");
            return;
        }

        float range = sDynamicScaling->GetWorldRange(map);
        std::list<Creature*> creatures;
        Acore::AnyUnitInObjectRangeCheck check(player, range);
        Acore::CreatureListSearcher<Acore::AnyUnitInObjectRangeCheck> searcher(player, creatures, check);
        Cell::VisitObjects(player, searcher, range);

        // One line per entry: the closest one stands for the others
        struct Line
        {
            Creature* creature = nullptr;
            float distance = 0.0f;
            uint32 count = 0;
        };
        std::map<uint32, Line> byEntry;
        for (Creature* creature : creatures)
        {
            if (creature->IsPet() || creature->IsTotem() || creature->IsTrigger() || !player->CanSeeOrDetect(creature))
                continue;

            Line& line = byEntry[creature->GetEntry()];
            float distance = player->GetDistance(creature);
            if (!line.creature || distance < line.distance)
            {
                line.creature = creature;
                line.distance = distance;
            }
            ++line.count;
        }

        std::vector<Line> lines;
        for (auto const& [entry, line] : byEntry)
            lines.push_back(line);
        std::sort(lines.begin(), lines.end(), [](Line const& a, Line const& b) { return a.distance < b.distance; });
        if (lines.size() > NEAR_LIMIT)
            lines.resize(NEAR_LIMIT);

        for (Line const& line : lines)
        {
            uint8 own = 0;
            uint8 simple = 0;
            uint8 advanced = 0;
            sDynamicScaling->PreviewWorldLevels(line.creature, player, own, simple, advanced);
            Send(player, Acore::StringFormat("N\t{}\t{}\t{}\t{}\t{}\t{}\t{}", line.creature->GetEntry(),
                Clean(line.creature->GetName()), own, simple, advanced, line.creature->GetLevel(), line.count));
        }

        Send(player, Acore::StringFormat("E\tNEAR\t{}", lines.size()));
    }

    bool HandleAddonMessage(Player* player, std::string const& msg)
    {
        std::string prefix = std::string(ADDON_PREFIX) + "\t";
        if (msg.compare(0, prefix.size(), prefix) != 0)
            return false;

        DSConfig const& config = sDynamicScaling->Config();
        if (!config.enable)
        {
            Send(player, "X\tDynamic Scaling is off on this server.");
            return true;
        }

        std::string body = msg.substr(prefix.size());
        if (body == "HELLO" || body.compare(0, 6, "HELLO\t") == 0)
        {
            // Which addon version is talking: tell the player (in chat, which every version shows) if it doesn't match
            uint32 version = body.size() > 6 ? uint32(std::max(0, std::atoi(body.c_str() + 6))) : 1;
            Send(player, Acore::StringFormat("V\t{}", DS_ADDON_VERSION));
            if (version != DS_ADDON_VERSION)
                ChatHandler(player->GetSession()).PSendSysMessage("|cff4CFF00[Dynamic Scaling]|r Your addon is version "
                    "{}, this server expects version {}: {} it from "
                    "https://github.com/TheSCREWEDSoftware/mod-dynamic-scaling/releases/tag/v{}", version,
                    DS_ADDON_VERSION, version < DS_ADDON_VERSION ? "update" : "use the matching version of",
                    DS_ADDON_VERSION);
            SendMode(player);
            SendZone(player);
            Send(player, "E\tHELLO\t0");
        }
        else if (body.compare(0, 4, "SET\t") == 0)
        {
            if (!config.playerToggle)
                Send(player, "X\tScaling can't be changed on this server.");
            else
            {
                uint32 value = uint32(std::max(0, std::atoi(body.c_str() + 4)));
                ScalingMode mode = value == 1 ? ScalingMode::Simple :
                    value == 2 ? ScalingMode::Advanced : ScalingMode::Off;
                sDynamicScaling->SetPlayerChoice(player, mode);
            }

            SendMode(player);
            Send(player, "E\tSET\t0");
        }
        else if (body == "NEAR")
            SendNear(player);
        else
            Send(player, "X\tUnknown request.");

        return true;
    }
}

class DynamicScalingAddonScript : public PlayerScript
{
public:
    DynamicScalingAddonScript() : PlayerScript("DynamicScalingAddonScript",
        { PLAYERHOOK_CAN_PLAYER_USE_PRIVATE_CHAT }) { }

    using PlayerScript::OnPlayerCanUseChat;

    bool OnPlayerCanUseChat(Player* player, uint32 type, uint32 language, std::string& msg, Player* receiver) override
    {
        if (type != CHAT_MSG_WHISPER || language != LANG_ADDON || receiver != player)
            return true;

        return !HandleAddonMessage(player, msg);
    }
};

// The open world choice in the Temucraft Settings window (mod-temucraft-player-settings, Scaling and difficulty), the
// same as .scaling simple | advanced | off. Without that module nobody reads it.
static void RegisterScalingChoice()
{
    TemucraftChoice c;
    c.id = "dscale_mode";
    c.category = "scaling";
    c.order = 0;
    c.label = "Open world scaling";
    c.tip = "Simple: creatures trail behind your level anywhere. Advanced: they trail behind you inside each zone's "
        "level range. No Scaling: creatures keep their own levels. Saved for this character.";
    c.type = TemucraftChoiceType::Enum;
    c.options = { { 0, "No Scaling" }, { 0, "Simple" }, { 0, "Advanced" } };
    c.max = 2.0f;
    c.since = 1;
    c.shown = [](Player*) { return sDynamicScaling->Config().enable; };
    c.changeable = [](Player*) { return sDynamicScaling->Config().playerToggle; };
    c.get = [](Player* player)
    {
        uint32 mode = uint32(sDynamicScaling->GetPlayerMode(player));
        return mode > 2 ? 1.0f : float(mode);   // Default (255): Simple, as the module treats it
    };
    c.defaultValue = [](Player*)
    {
        uint32 mode = uint32(sDynamicScaling->Config().playerDefault);
        return mode > 2 ? 1.0f : float(mode);
    };
    c.source = [](Player*) { return std::string("character"); };
    c.set = [](Player* player, float value)
    {
        uint32 v = uint32(value);
        sDynamicScaling->SetPlayerChoice(player, v == 1 ? ScalingMode::Simple : v == 2 ? ScalingMode::Advanced : ScalingMode::Off);
        SendMode(player);   // the DynamicScaling addon's window follows
        return std::string();
    };
    TemucraftRegisterChoice(std::move(c));
}

void AddDynamicScalingAddonScripts()
{
    new DynamicScalingAddonScript();
    RegisterScalingChoice();
}
