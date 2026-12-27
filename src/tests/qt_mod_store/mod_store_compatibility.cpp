// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

#include <QCoreApplication>
#include <QTest>
#include <QThread>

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

        // peek() reads without promoting the entry in LRU order.
        const auto* peeked = cache.peek(u"m3"_s);
        QVERIFY(peeked != nullptr);
        QCOMPARE(peeked->name, u"Three Updated"_s);
        cache.insert(u"m6"_s, make_mod(u"m6"_s, u"Six"_s));
        QCOMPARE(cache.size(), 3);
        QVERIFY(!cache.contains(u"m4"_s));
        QVERIFY(cache.contains(u"m3"_s));
        QVERIFY(cache.contains(u"m5"_s));
        QVERIFY(cache.contains(u"m6"_s));

        cache.clear();
        QCOMPARE(cache.size(), 0);
        QVERIFY(!cache.contains(u"m3"_s));
    }

    void tryModCompatibilityPendingAndResolved() {
        QHash<QString, GameIdentity> resolved;
        const auto cached_lookup = [&](const QString& title) -> std::optional<GameIdentity> {
            const auto it = resolved.constFind(title);
            return it == resolved.cend() ? std::nullopt : std::optional<GameIdentity>{it.value()};
        };

        Mod sub_mod;
        sub_mod.id = u"mod-async"_s;
        sub_mod.source = Source::Submission;
        sub_mod.title_ids = {TitleA, TitleB};
        sub_mod.versions = {
            MakeVersion(TitleA, u"1.2.0"_s, BuildA),
            MakeVersion(TitleB, u"2.0.0"_s, BuildA),
        };

        // Pending single-game lookup returns std::nullopt without blocking.
        QCOMPARE(CompatibilityIdentityTargets(sub_mod, TitleA), QStringList{TitleA});
        QCOMPARE(TryModCompatibility(sub_mod, TitleA, cached_lookup, RunningBuild), std::nullopt);

        // External / GameBanana mods never require local game identity lookups.
        Mod gb_mod;
        gb_mod.id = u"gb-async"_s;
        gb_mod.source = Source::GameBanana;
        gb_mod.title_ids = {TitleA};
        QVERIFY(CompatibilityIdentityTargets(gb_mod, TitleA).isEmpty());
        QVERIFY(CompatibilityIdentityTargets(gb_mod, QString{}).isEmpty());
        QCOMPARE(TryModCompatibility(gb_mod, QString{}, cached_lookup, RunningBuild),
                 std::optional{Compatibility::Unknown});

        // All-games mode stays pending until needed identities arrive, or short-circuits on Match.
        QCOMPARE(CompatibilityIdentityTargets(sub_mod, QString{}), (QStringList{TitleA, TitleB}));
        QCOMPARE(TryModCompatibility(sub_mod, QString{}, cached_lookup, RunningBuild),
                 std::nullopt);

        resolved.insert(TitleB, {.installed = true, .display_version = u"1.0.0"_s, .build_id = BuildB});
        QCOMPARE(TryModCompatibility(sub_mod, QString{}, cached_lookup, RunningBuild),
                 std::nullopt);
        QCOMPARE(TryModCompatibility(sub_mod, TitleB, cached_lookup, RunningBuild),
                 std::optional{Compatibility::Mismatch});

        resolved.insert(TitleA, {.installed = true, .display_version = u"1.2.0"_s, .build_id = BuildA});
        QCOMPARE(TryModCompatibility(sub_mod, TitleA, cached_lookup, RunningBuild),
                 std::optional{Compatibility::Match});
        QCOMPARE(TryModCompatibility(sub_mod, QString{}, cached_lookup, RunningBuild),
                 std::optional{Compatibility::Match});

        // Short-circuit Match even if another title is still pending.
        resolved.remove(TitleB);
        QCOMPARE(TryModCompatibility(sub_mod, QString{}, cached_lookup, RunningBuild),
                 std::optional{Compatibility::Match});
    }

    void asyncIdentityResolverNonBlockingAndUpdates() {
        const auto* ui_thread = QThread::currentThread();
        std::mutex gate_mutex;
        std::condition_variable gate_cv;
        bool release_lookup = false;
        bool lookup_started = false;
        QStringList lookup_order;
        std::atomic<int> lookup_calls{0};
        std::atomic<bool> ran_on_background_thread{true};
        QHash<QString, GameIdentity> delivered;
        QStringList delivered_order;

        const QString TitleC = u"0100C1D2E3F40000"_s;

        AsyncIdentityResolver resolver(
            [&](const QString& title) -> GameIdentity {
                if (QThread::currentThread() == ui_thread) {
                    ran_on_background_thread.store(false);
                }
                lookup_calls.fetch_add(1);
                {
                    std::unique_lock lock{gate_mutex};
                    lookup_order.append(title);
                    lookup_started = true;
                    gate_cv.notify_all();
                    gate_cv.wait(lock, [&] { return release_lookup; });
                }
                if (title == TitleA) {
                    return {.installed = true, .display_version = u"1.2.0"_s, .build_id = BuildA};
                }
                if (title == TitleC) {
                    return {.installed = true, .display_version = u"3.0.0"_s, .build_id = BuildB};
                }
                return {.installed = false};
            },
            [&](const QString& title, const GameIdentity& identity) {
                QCOMPARE(QThread::currentThread(), ui_thread);
                delivered.insert(title, identity);
                delivered_order.append(title);
            });

        // Request returns immediately without blocking the UI thread even while lookup is gated.
        QVERIFY(!resolver.Cached(TitleA).has_value());
        QVERIFY(resolver.Request(TitleA));
        QVERIFY(resolver.Request(TitleA)); // Deduplicated while in-flight / queued.
        QVERIFY(!resolver.Cached(TitleA).has_value());

        {
            std::unique_lock lock{gate_mutex};
            QVERIFY(gate_cv.wait_for(lock, std::chrono::seconds(5), [&] { return lookup_started; }));
        }

        // Enqueue TitleB normally, then prioritize TitleC ahead of TitleB while TitleA is in flight.
        QVERIFY(resolver.Request(TitleB));
        QVERIFY(resolver.Request(TitleC, true));

        {
            std::scoped_lock lock{gate_mutex};
            release_lookup = true;
        }
        gate_cv.notify_all();

        QTRY_COMPARE(delivered.size(), 3);
        QVERIFY(ran_on_background_thread.load());
        QCOMPARE(lookup_calls.load(), 3);
        QCOMPARE(lookup_order, (QStringList{TitleA, TitleC, TitleB}));
        QCOMPARE(delivered_order, (QStringList{TitleA, TitleC, TitleB}));

        const auto cached_a = resolver.Cached(TitleA);
        QVERIFY(cached_a.has_value());
        QVERIFY(cached_a->installed);
        QCOMPARE(cached_a->display_version, u"1.2.0"_s);
        QCOMPARE(cached_a->build_id, BuildA);

        // Already cached titles return false and do not trigger another background lookup.
        QVERIFY(!resolver.Request(TitleA));
        QCOMPARE(lookup_calls.load(), 3);

        // Compatibility updates from pending to Match once resolved.
        Mod mod;
        mod.id = u"mod-resolved"_s;
        mod.source = Source::Submission;
        mod.title_ids = {TitleA};
        mod.versions = {MakeVersion(TitleA, u"1.2.0"_s, BuildA)};
        QCOMPARE(TryModCompatibility(
                     mod, TitleA, [&](const QString& id) { return resolver.Cached(id); },
                     RunningBuild),
                 std::optional{Compatibility::Match});
    }

    void asyncIdentityResolverResetCancelAndDestroySafety() {
        std::mutex gate_mutex;
        std::condition_variable gate_cv;
        bool allow_first = false;
        bool first_started = false;
        std::atomic<int> calls{0};
        QStringList delivered_versions;
        QStringList looked_up;

        // 1. Reset() invalidates an in-flight stale result and forces a fresh lookup.
        {
            AsyncIdentityResolver resolver(
                [&](const QString& title) -> GameIdentity {
                    const int call = calls.fetch_add(1) + 1;
                    {
                        std::unique_lock lock{gate_mutex};
                        looked_up.append(title);
                        if (call == 1) {
                            first_started = true;
                            gate_cv.notify_all();
                            gate_cv.wait(lock, [&] { return allow_first; });
                            return {.installed = true, .display_version = u"1.0.0"_s, .build_id = BuildB};
                        }
                    }
                    return {.installed = true, .display_version = u"1.2.0"_s, .build_id = BuildA};
                },
                [&](const QString&, const GameIdentity& identity) {
                    delivered_versions.append(identity.display_version);
                });

            QVERIFY(resolver.Request(TitleA));
            QVERIFY(resolver.Request(TitleB)); // Queued behind TitleA.
            {
                std::unique_lock lock{gate_mutex};
                QVERIFY(gate_cv.wait_for(lock, std::chrono::seconds(5),
                                         [&] { return first_started; }));
            }

            // CancelPending drops TitleB before it starts; Reset invalidates in-flight TitleA.
            resolver.CancelPending();
            resolver.Reset();
            QVERIFY(resolver.Request(TitleA));

            {
                std::scoped_lock lock{gate_mutex};
                allow_first = true;
            }
            gate_cv.notify_all();

            QTRY_COMPARE(delivered_versions.size(), 1);
            QCoreApplication::processEvents();
            QCOMPARE(delivered_versions, QStringList{u"1.2.0"_s});
            QCOMPARE(looked_up, (QStringList{TitleA, TitleA}));
            QVERIFY(!resolver.Cached(TitleB).has_value());
            QCOMPARE(resolver.Cached(TitleA)->display_version, u"1.2.0"_s);
        }

        // 2. Destroying the resolver while lookups are queued/in-flight drops pending work and
        //    never invokes callbacks after destruction.
        std::atomic<int> callback_after_destroy{0};
        std::atomic<int> destroy_lookup_calls{0};
        bool destroy_started = false;
        {
            AsyncIdentityResolver resolver(
                [&](const QString&) -> GameIdentity {
                    const int call = destroy_lookup_calls.fetch_add(1) + 1;
                    std::unique_lock lock{gate_mutex};
                    if (call == 1) {
                        destroy_started = true;
                        gate_cv.notify_all();
                        gate_cv.wait_for(lock, std::chrono::milliseconds(30), [] { return false; });
                    }
                    return {.installed = true, .display_version = u"2.0.0"_s, .build_id = BuildA};
                },
                [&](const QString&, const GameIdentity&) {
                    callback_after_destroy.fetch_add(1);
                });

            QVERIFY(resolver.Request(TitleA));
            QVERIFY(resolver.Request(TitleB));
            {
                std::unique_lock lock{gate_mutex};
                QVERIFY(gate_cv.wait_for(lock, std::chrono::seconds(5),
                                         [&] { return destroy_started; }));
            }
            // Scope exit destroys resolver while TitleA is in flight and TitleB is queued.
        }
        QCoreApplication::processEvents();
        QCOMPARE(callback_after_destroy.load(), 0);
        QCOMPARE(destroy_lookup_calls.load(), 1);

        // 3. Destroying the resolver after a worker has already posted a queued UI callback
        //    safely drops that queued event when the event loop later drains.
        std::atomic<int> post_destroy_callbacks{0};
        bool posted_done = false;
        {
            AsyncIdentityResolver resolver(
                [&](const QString&) -> GameIdentity {
                    std::scoped_lock lock{gate_mutex};
                    posted_done = true;
                    gate_cv.notify_all();
                    return {.installed = true, .display_version = u"4.0.0"_s, .build_id = BuildA};
                },
                [&](const QString&, const GameIdentity&) {
                    post_destroy_callbacks.fetch_add(1);
                });
            QVERIFY(resolver.Request(TitleA));
            {
                std::unique_lock lock{gate_mutex};
                QVERIFY(gate_cv.wait_for(lock, std::chrono::seconds(5),
                                         [&] { return posted_done; }));
            }
            // Give the worker a brief moment to post the queued event before destroying without
            // running processEvents().
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        QCoreApplication::processEvents();
        QCOMPARE(post_destroy_callbacks.load(), 0);
    }
};

QTEST_GUILESS_MAIN(ModStoreCompatibilityTest)
#include "mod_store_compatibility.moc"
