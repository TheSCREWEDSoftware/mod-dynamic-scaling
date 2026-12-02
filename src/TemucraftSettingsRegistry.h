/*
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the
 * Free Software Foundation; either version 2 of the License, or (at your
 * option) any later version.
 */

// The player choices shown in the client's Temucraft Settings window (TemucraftSettings.lua in
// mod-temucraft-client-version). Every module that has a choice for players registers it here once at startup (from
// its Add...Scripts function); mod-temucraft-player-settings sends the list to the window and changes a choice when
// the player clicks it (addon prefix TSET, see its README). A module still builds and works without the settings
// module: then nobody reads the list.
// One header, copied into every module that registers choices: mod-temucraft-player-settings (the canonical copy),
// mod-temucraft-classes, mod-temucraft-auto-learn, mod-dynamic-scaling. The copies must stay identical (all modules
// share one include path): change the one in mod-temucraft-player-settings, then run
// _tools\check_shared_headers.py --fix.
//
// Settings version: every choice has `since`, the settings version that added it or last changed what it does. The
// window remembers the highest version it showed; when the server has a higher one the window opens by itself after
// login and marks those choices "New". Adding a choice (or changing one): give it since = the highest version in use
// + 1 (the list of versions is in mod-temucraft-player-settings' README).
#pragma once

#include "Player.h"
#include <functional>
#include <string>
#include <vector>

enum class TemucraftChoiceType : uint8
{
    Bool = 0,     // a switch: 0 / 1
    Enum = 1,     // one of `options`: 0 .. options.size() - 1
    Number = 2,   // min .. max in steps of `step` (a slider)
    Action = 3    // a button (set is called with 1)
};

struct TemucraftChoiceOption
{
    uint32 textId = 0;   // module_string id of the name (0 = only `label`)
    std::string label;
};

struct TemucraftChoice
{
    std::string id;           // unique; letters, digits, '_' and '.' only
    std::string category;     // the window's left list: gameplay, combat, accessibility, scaling, prompts, experience, rest
    std::string group;        // sub-header on the page ("" = none); shown as written (module text: groupText)
    uint32 order = 0;         // place on the page (lower first)
    std::string module;       // module_string module of the texts ("" = the English texts only)
    uint32 groupText = 0;
    uint32 labelText = 0;
    std::string label;
    uint32 tipText = 0;
    std::string tip;          // one or two short sentences for the tooltip
    TemucraftChoiceType type = TemucraftChoiceType::Bool;
    std::vector<TemucraftChoiceOption> options;   // Enum
    float min = 0.0f, max = 1.0f, step = 1.0f;    // Number
    uint32 since = 1;         // settings version that added or last changed it
    uint32 permission = 0;    // RBAC permission needed to change it (0 = none), the same as its text command

    std::function<bool(Player*)> shown;          // in the window at all (nullptr = yes)
    std::function<bool(Player*)> changeable;     // the player may change it (nullptr = yes); otherwise shown locked
    std::function<float(Player*)> get;           // the value in use
    std::function<float(Player*)> defaultValue;  // what Defaults goes back to (nullptr = no Defaults for it)
    std::function<std::string(Player*)> source;  // where the value comes from ("character", "account", "server" or "")
    // Change it: "" when done, else the reason shown to the player. Called only when changeable and permitted, with
    // a value already checked against the type, options and range.
    std::function<std::string(Player*, float)> set;
    // Back to the default (nullptr: set(defaultValue))
    std::function<std::string(Player*)> reset;
};

inline std::vector<TemucraftChoice>& TemucraftChoices()
{
    static std::vector<TemucraftChoice> list;
    return list;
}

// Call once at startup per choice (a second registration with the same id replaces the first).
inline void TemucraftRegisterChoice(TemucraftChoice choice)
{
    for (TemucraftChoice& c : TemucraftChoices())
        if (c.id == choice.id)
        {
            c = std::move(choice);
            return;
        }
    TemucraftChoices().push_back(std::move(choice));
}
