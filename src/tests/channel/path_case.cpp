// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "lichii/channel/path_case.h"

using namespace Channel::PathCase;

namespace {

std::string Lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; });
    return s;
}

// A made-up file system where each folder has its own case rule, as Windows allows.
struct Folder {
    std::vector<std::string> names;
    bool ignores_case = false;
    std::vector<std::string> dangling{}; // Listed, but open under no spelling (broken links).
};

std::optional<bool> Probe(const std::map<std::string, Folder>& system, const std::string& path) {
    const Folder& folder = system.at(path);
    return LookupIgnoresCase(folder.names, [&folder](const std::string& name) {
        const auto same = [&](const std::string& n) {
            return folder.ignores_case ? Lower(n) == Lower(name) : n == name;
        };
        if (std::any_of(folder.dangling.begin(), folder.dangling.end(), same)) {
            return false;
        }
        return std::any_of(folder.names.begin(), folder.names.end(), same);
    });
}

} // namespace

TEST_CASE("Path case swaps every letter of a name", "[channel][path_case]") {
    REQUIRE(SwapCase("Games") == "gAMES");
    REQUIRE(SwapCase("abc.NSP") == "ABC.nsp");
    REQUIRE(SwapCase("123").empty());
}

TEST_CASE("Folder case rule comes from inside the folder", "[channel][path_case]") {
    const std::map<std::string, Folder> system{
        // A case-insensitive drive holding a case-sensitive folder.
        {"C:/", {{"Roms", "Saves"}, true}},
        {"C:/Roms", {{"Zelda.nsp", "zelda.nsp"}, false}},
        {"C:/Games", {{"Mario.nsp"}, false}},
        {"C:/Saves", {{"Player"}, true}},
        // Two distinct folders spelled alike on a case-sensitive disk.
        {"/media", {{"Games", "gAMES"}, false}},
        // A broken link listed first decides nothing; the next entry does.
        {"C:/Links", {{"broken", "Game.nsp"}, true, {"broken"}}},
        {"/links", {{"broken", "Game.nsp"}, false, {"broken"}}},
        {"/only-broken", {{"broken"}, true, {"broken"}}},
        // Nothing with a letter to try.
        {"/numbers", {{"123", "4.5"}, false}},
        {"/empty", {{}, false}},
    };
    REQUIRE(Probe(system, "C:/") == true);
    REQUIRE(Probe(system, "C:/Saves") == true);
    // The parent ignores case, the folder does not: the folder's own rule counts.
    REQUIRE(Probe(system, "C:/Roms") == false);
    REQUIRE(Probe(system, "C:/Games") == false);
    // Another entry with the swapped spelling is a separate entry, not the same one found again.
    REQUIRE(Probe(system, "/media") == false);
    REQUIRE(Probe(system, "C:/Links") == true);
    REQUIRE(Probe(system, "/links") == false);
    REQUIRE_FALSE(Probe(system, "/only-broken").has_value());
    REQUIRE_FALSE(Probe(system, "/numbers").has_value());
    REQUIRE_FALSE(Probe(system, "/empty").has_value());
}
