// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QTest>

#include "lichii/mod_store/mod_store_compatibility.h"

using namespace ModStore;
using namespace Qt::StringLiterals;

namespace {

const QString TitleA = u"0100A1B2C3D4E000"_s;
const QString TitleB = u"0100B1C2D3E4F000"_s;
const QString BuildA = QString(64, u'a');
const QString BuildB = QString(64, u'b');
const QString RunningBuild = u"build-200"_s;

Version MakeVersion(const QString& title, const QString& game_version, const QString& build_id,
                    const QString& min_lichii = u"build-150"_s) {
    return Version{
        .id = u"v1"_s,
        .title_id = title,
        .game_version = game_version,
        .build_id = build_id,
        .min_lichii_build = min_lichii,
    };
}

} // namespace

class ModStoreCompatibilityTest final : public QObject {
    Q_OBJECT

private slots:
    void matchVersionStates() {
        const GameIdentity game_ok{.installed = true, .display_version = u"1.2.0"_s, .build_id = BuildA};

        QCOMPARE(MatchVersion(TitleA, game_ok, MakeVersion(TitleA, u"1.2.0"_s, BuildA),
                              RunningBuild),
                 Compatibility::Match);
        QCOMPARE(MatchVersion(TitleA, game_ok, MakeVersion(TitleA, u"1.2.0"_s, BuildA.toUpper()),
                              RunningBuild),
                 Compatibility::Match);

        // Version, build, title, or minimum Lichii build mismatches.
        QCOMPARE(MatchVersion(TitleA, game_ok, MakeVersion(TitleA, u"1.1.0"_s, BuildA),
                              RunningBuild),
                 Compatibility::Mismatch);
        QCOMPARE(MatchVersion(TitleA, game_ok, MakeVersion(TitleA, u"1.2.0"_s, BuildB),
                              RunningBuild),
                 Compatibility::Mismatch);
        QCOMPARE(MatchVersion(TitleB, game_ok, MakeVersion(TitleA, u"1.2.0"_s, BuildA),
                              RunningBuild),
                 Compatibility::Mismatch);
        QCOMPARE(MatchVersion(TitleA, game_ok,
                              MakeVersion(TitleA, u"1.2.0"_s, BuildA, u"build-201"_s),
                              RunningBuild),
                 Compatibility::Mismatch);

        // Missing local game metadata yields Unknown rather than false Match/Mismatch.
        QCOMPARE(MatchVersion(TitleA, {.installed = false},
                              MakeVersion(TitleA, u"1.2.0"_s, BuildA), RunningBuild),
                 Compatibility::Unknown);
        QCOMPARE(MatchVersion(TitleA, {.installed = true, .display_version = u"1.2.0"_s},
                              MakeVersion(TitleA, u"1.2.0"_s, BuildA), RunningBuild),
                 Compatibility::Unknown);
        QCOMPARE(MatchVersion(TitleA, game_ok, MakeVersion(TitleA, u"1.2.0"_s, BuildA), QString{}),
                 Compatibility::Unknown);
    }

    void matchGitHubStates() {
        const GameIdentity game_ok{.installed = true, .display_version = u"1.2.0"_s, .build_id = BuildA};
        const GitHubBuild main_prefix{.id = BuildA.left(16).toUpper(), .main = true};
        const GitHubBuild other_prefix{.id = BuildB.left(16), .main = true};
        const GitHubBuild empty_main{.id = QString{}, .main = true};
        const GitHubBuild empty_sub{.id = QString{}, .main = false};
        const GitHubBuild exact_sub{.id = BuildA, .main = false};
        const GitHubBuild short_sub{.id = BuildA.left(16), .main = false};

        QCOMPARE(MatchGitHubBuild(game_ok, main_prefix), Compatibility::Match);
        QCOMPARE(MatchGitHubBuild(game_ok, other_prefix), Compatibility::Mismatch);
        QCOMPARE(MatchGitHubBuild(game_ok, empty_main), Compatibility::Unknown);
        QCOMPARE(MatchGitHubBuild(game_ok, empty_sub), Compatibility::Unknown);
        QCOMPARE(MatchGitHubBuild(game_ok, exact_sub), Compatibility::Match);
        QCOMPARE(MatchGitHubBuild(game_ok, short_sub), Compatibility::Unknown);
        QCOMPARE(MatchGitHubBuild({.installed = false}, main_prefix), Compatibility::Unknown);

        Mod empty_gh_mod;
        empty_gh_mod.id = u"gh-empty"_s;
        empty_gh_mod.source = Source::GitHub;
        empty_gh_mod.title_ids = {TitleA};
        empty_gh_mod.github = GitHubListing{
            .repository = u"owner/repo"_s,
            .commit = u"0123456789abcdef"_s,
            .builds = {GitHubBuild{.id = QString{}, .main = true, .download = GitHubDownload{}}},
        };
        QCOMPARE(ModCompatibilityForTarget(empty_gh_mod, TitleA, game_ok, RunningBuild),
                 Compatibility::Unknown);
    }

    void identityPrewarmScoping() {
        const QList<LibraryGame> library{
            LibraryGame{.title_id = TitleA, .name = u"Game A"_s, .icon = {}},
            LibraryGame{.title_id = TitleB, .name = u"Game B"_s, .icon = {}},
        };
        // Single-game mode prewarms only the selected title, never the entire library.
        QCOMPARE(IdentityPrewarmTargets(TitleA, library), QStringList{TitleA});
        // All-games mode avoids eager full-library prewarming on open (identities load lazily).
        QVERIFY(IdentityPrewarmTargets(QString{}, library).isEmpty());
    }

    void modTileCompatibilitySummary() {
        const auto lookup = [](const QString& title) -> GameIdentity {
            if (title == TitleA) {
                return {.installed = true, .display_version = u"1.2.0"_s, .build_id = BuildA};
            }
            if (title == TitleB) {
                return {.installed = true, .display_version = u"1.0.0"_s, .build_id = BuildB};
            }
            return {};
        };

        // Mod with multiple versions: Match if at least one version matches selected title.
        Mod sub_mod;
        sub_mod.id = u"mod-1"_s;
        sub_mod.source = Source::Submission;
        sub_mod.title_ids = {TitleA};
        sub_mod.versions = {
            MakeVersion(TitleA, u"1.1.0"_s, BuildB),
            MakeVersion(TitleA, u"1.2.0"_s, BuildA),
            MakeVersion(TitleA, u"1.2.0"_s, BuildA),
        };
        QCOMPARE(ModCompatibility(sub_mod, TitleA, lookup, RunningBuild), Compatibility::Match);
        QCOMPARE(ModTargetGameVersions(sub_mod, TitleA), (QStringList{u"1.1.0"_s, u"1.2.0"_s}));

        // Selected title whose installed version differs from all offered versions -> Mismatch.
        sub_mod.title_ids = {TitleB};
        sub_mod.versions = {MakeVersion(TitleB, u"2.0.0"_s, BuildA)};
        QCOMPARE(ModCompatibility(sub_mod, TitleB, lookup, RunningBuild), Compatibility::Mismatch);

        // All-games mode uses installed titles: Match if any installed title matches.
        Mod multi_mod;
        multi_mod.id = u"mod-2"_s;
        multi_mod.source = Source::Submission;
        multi_mod.title_ids = {TitleA, TitleB};
        multi_mod.versions = {
            MakeVersion(TitleA, u"1.2.0"_s, BuildA),
            MakeVersion(TitleB, u"2.0.0"_s, BuildA),
        };
        QCOMPARE(ModCompatibility(multi_mod, QString{}, lookup, RunningBuild), Compatibility::Match);
        QCOMPARE(ModCompatibility(multi_mod, TitleB, lookup, RunningBuild), Compatibility::Mismatch);

        // External GameBanana mods stay Unverified (Unknown).
        Mod gb_mod;
        gb_mod.id = u"gb-1"_s;
        gb_mod.source = Source::GameBanana;
        gb_mod.title_ids = {TitleA};
        QCOMPARE(ModCompatibility(gb_mod, TitleA, lookup, RunningBuild), Compatibility::Unknown);

        // All-games mode with installed-but-mismatched title (and an unowned title) -> Mismatch.
        const QString TitleC = u"0100C1D2E3F40000"_s;
        Mod mismatched_all_games;
        mismatched_all_games.id = u"mod-3"_s;
        mismatched_all_games.source = Source::Submission;
        mismatched_all_games.title_ids = {TitleC, TitleB};
        mismatched_all_games.versions = {
            MakeVersion(TitleC, u"1.2.0"_s, BuildA),
            MakeVersion(TitleB, u"2.0.0"_s, BuildA),
        };
        QCOMPARE(ModCompatibility(mismatched_all_games, QString{}, lookup, RunningBuild),
                 Compatibility::Mismatch);
        QCOMPARE(ModCompatibility(multi_mod, QString{},
                                  [&](const QString& title) -> GameIdentity {
                                      return title == TitleB ? lookup(TitleB) : GameIdentity{};
                                  },
                                  RunningBuild),
                 Compatibility::Mismatch);
    }

    void buildAndBuildIdValidation() {
        QVERIFY(KnownBuild(BuildA));
        QVERIFY(KnownBuild(BuildA.toUpper()));
        QVERIFY(!KnownBuild(QString(64, u'0')));
        QVERIFY(!KnownBuild(BuildA + u'\n'));
        QVERIFY(!KnownBuild(BuildA.left(63)));
        QVERIFY(!KnownBuild(BuildA + u'a'));
        QVERIFY(!KnownBuild(QString(64, u'g')));

        QCOMPARE(BuildOrdinal(u"build-200"_s), std::optional<qulonglong>{200});
        QCOMPARE(BuildOrdinal(u"build-200\n"_s), std::nullopt);
        QCOMPARE(BuildOrdinal(u"build-0"_s), std::nullopt);
        QCOMPARE(BuildOrdinal(u"v1"_s), std::nullopt);
    }

    void detailCacheLruEviction() {
        DetailCache cache(3);
        const auto make_mod = [](const QString& id, const QString& name) {
            Mod mod;
            mod.id = id;
            mod.name = name;
            return mod;
        };

        cache.insert(QString{}, make_mod(QString{}, u"Ignored"_s));
        QCOMPARE(cache.size(), 0);

        cache.insert(u"m1"_s, make_mod(u"m1"_s, u"One"_s));
        cache.insert(u"m2"_s, make_mod(u"m2"_s, u"Two"_s));
        cache.insert(u"m3"_s, make_mod(u"m3"_s, u"Three"_s));
        QCOMPARE(cache.size(), 3);

        // Accessing m1 promotes it to MRU so inserting m4 evicts m2 (the oldest unaccessed entry).
        const auto* hit = cache.find(u"m1"_s);
        QVERIFY(hit != nullptr);
        QCOMPARE(hit->name, u"One"_s);

        cache.insert(u"m4"_s, make_mod(u"m4"_s, u"Four"_s));
        QCOMPARE(cache.size(), 3);
        QVERIFY(cache.contains(u"m1"_s));
        QVERIFY(!cache.contains(u"m2"_s));
        QCOMPARE(cache.find(u"m2"_s), nullptr);
        QVERIFY(cache.contains(u"m3"_s));
        QVERIFY(cache.contains(u"m4"_s));

        // Updating an existing entry refreshes its payload and promotes it to MRU without growing.
        cache.insert(u"m3"_s, make_mod(u"m3"_s, u"Three Updated"_s));
        cache.insert(u"m5"_s, make_mod(u"m5"_s, u"Five"_s));
        QCOMPARE(cache.size(), 3);
        QVERIFY(!cache.contains(u"m1"_s));
        QVERIFY(cache.contains(u"m3"_s));
        QVERIFY(cache.contains(u"m4"_s));
        QVERIFY(cache.contains(u"m5"_s));
        QCOMPARE(cache.find(u"m3"_s)->name, u"Three Updated"_s);

        cache.clear();
        QCOMPARE(cache.size(), 0);
        QVERIFY(!cache.contains(u"m3"_s));
    }
};

QTEST_GUILESS_MAIN(ModStoreCompatibilityTest)
#include "mod_store_compatibility.moc"
