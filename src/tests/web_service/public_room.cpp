// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
#include <jwt/jwt.hpp>
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

#include "common/httplib.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "network/announce_multiplayer_session.h"
#include "network/network.h"
#include "web_service/announce_room_json.h"
#include "web_service/verify_user_jwt.h"

namespace {

using namespace std::chrono_literals;
using WebService::WebResult;
using Code = WebResult::Code;

template <typename Func>
bool WaitUntil(Func&& func) {
    const auto end = std::chrono::steady_clock::now() + 10s;
    while (!func()) {
        if (std::chrono::steady_clock::now() > end) {
            return false;
        }
        std::this_thread::sleep_for(5ms);
    }
    return true;
}

/// What a scripted service was asked. It outlives the session, which owns the backend.
struct Script {
    std::mutex mutex;
    std::vector<WebResult> registers; ///< Answers in order; the last one repeats
    std::vector<WebResult> updates;
    std::size_t registered{};
    std::size_t updated{};
    std::size_t deleted{};

    static WebResult Answer(const std::vector<WebResult>& answers, std::size_t index) {
        return answers[std::min(index, answers.size() - 1)];
    }
    std::size_t Registered() {
        std::scoped_lock lock{mutex};
        return registered;
    }
    std::size_t Updated() {
        std::scoped_lock lock{mutex};
        return updated;
    }
    std::size_t Deleted() {
        std::scoped_lock lock{mutex};
        return deleted;
    }
};

class ScriptedBackend final : public AnnounceMultiplayerRoom::Backend {
public:
    explicit ScriptedBackend(Script& script_) : script{script_} {}

    void SetRoomInformation(const std::string&, const std::string&, const u16, const u32, const u32,
                            const bool, const AnnounceMultiplayerRoom::GameInfo&,
                            const std::vector<std::string>& = {}, bool = false,
                            bool = false) override {}
    void AddPlayer(const AnnounceMultiplayerRoom::Member&) override {}
    WebResult Update() override {
        std::scoped_lock lock{script.mutex};
        return Script::Answer(script.updates, script.updated++);
    }
    WebResult Register() override {
        std::scoped_lock lock{script.mutex};
        return Script::Answer(script.registers, script.registered++);
    }
    void ClearPlayers() override {}
    AnnounceMultiplayerRoom::RoomList GetRoomList() override {
        return {};
    }
    void Delete() override {
        std::scoped_lock lock{script.mutex};
        ++script.deleted;
    }

private:
    Script& script;
};

/// A room on this machine
struct OpenRoom {
    OpenRoom() {
        REQUIRE(Network::Init());
        REQUIRE(Network::GetRoom().lock()->Create("room", "", "127.0.0.1", 0, "", 4, "host", {},
                                                  nullptr, {}));
    }
    ~OpenRoom() {
        Network::Shutdown();
    }
};

const WebResult Success{Code::Success, "", "uid"};
const WebResult Down{Code::LibError, "Null response", ""};
const WebResult NoAccount{Code::CredentialsMissing, "Credentials needed", ""};
const WebResult NotFound{Code::HttpError, "404", ""};
const WebResult LoginNotFound{Code::HttpError, "Login failed: 404", ""};

std::string Pem(EVP_PKEY* key, bool is_private) {
    const std::unique_ptr<BIO, decltype(&BIO_free)> bio{BIO_new(BIO_s_mem()), &BIO_free};
    if (is_private) {
        PEM_write_bio_PrivateKey(bio.get(), key, nullptr, nullptr, 0, nullptr, nullptr);
    } else {
        PEM_write_bio_PUBKEY(bio.get(), key);
    }
    char* data{};
    const auto size = BIO_get_mem_data(bio.get(), &data);
    return std::string(data, static_cast<std::size_t>(size));
}

std::string PlayerToken(const std::string& private_key) {
    using namespace jwt::params;
    jwt::jwt_object token{algorithm("RS256"), secret(private_key)};
    token.add_claim("iss", "citra-core");
    token.add_claim("aud", "external-uid");
    token.add_claim("jti", "1");
    token.add_claim("iat", std::chrono::system_clock::now() - 1min);
    token.add_claim("username", "player");
    return token.signature();
}

/// A web service on this machine. Handlers are set before it starts. Declared after what they use,
/// as its destructor waits for them.
struct LocalService {
    ~LocalService() {
        server.stop();
    }
    void Start() {
        const int port = server.bind_to_any_port("127.0.0.1");
        url = fmt::format("http://127.0.0.1:{}", port);
        thread = std::jthread{[this] { server.listen_after_bind(); }};
        server.wait_until_ready();
    }

    httplib::Server server;
    std::string url;
    std::jthread thread;
};

} // Anonymous namespace

TEST_CASE("A public room registers once the service is back", "[web_service]") {
    OpenRoom room;
    Script script{.registers = {Down, {Code::HttpError, "503", ""}, Success}, .updates = {Success}};
    Core::AnnounceMultiplayerSession session{std::make_unique<ScriptedBackend>(script), 10ms};
    std::atomic<int> errors{};
    session.BindErrorCallback([&](const WebResult&) { ++errors; });
    session.Start();
    CHECK(WaitUntil([&] { return script.Updated() >= 2; }));
    session.Stop();
    CHECK(script.Registered() == 3);
    CHECK(errors == 2);
    CHECK(Network::GetRoom().lock()->GetVerifyUID() == "uid");
}

TEST_CASE("A public room without an account is not registered again", "[web_service]") {
    OpenRoom room;
    Script script{.registers = {NoAccount, Success}, .updates = {Success}};
    Core::AnnounceMultiplayerSession session{std::make_unique<ScriptedBackend>(script), 5ms};
    session.Start();
    REQUIRE(WaitUntil([&] { return script.Registered() == 1; }));
    std::this_thread::sleep_for(200ms);
    CHECK(script.Registered() == 1);
    CHECK(script.Updated() == 0);
    // The thread ended by itself: stopping it must not stop the next one
    session.Stop();
    session.Start();
    CHECK(WaitUntil([&] { return script.Updated() >= 2; }));
    session.Stop();
}

TEST_CASE("A public room the service forgot registers again", "[web_service]") {
    OpenRoom room;
    // The errors of a proxy for a while: no reply takes the room out of the list for good
    Script script{.registers = {Success, NotFound, NotFound, Success},
                  .updates = {Success, NotFound, Success}};
    Core::AnnounceMultiplayerSession session{std::make_unique<ScriptedBackend>(script), 10ms};
    REQUIRE(session.Register().result_code == Code::Success);
    session.Start();
    CHECK(WaitUntil([&] { return script.Updated() >= 4; }));
    session.Stop();
    CHECK(script.Registered() == 4);
}

TEST_CASE("A public room is not registered again when only the login fails", "[web_service]") {
    // The login's address wasn't found: that says nothing about the room
    OpenRoom room;
    Script script{.registers = {Success}, .updates = {Success, LoginNotFound, Success}};
    Core::AnnounceMultiplayerSession session{std::make_unique<ScriptedBackend>(script), 10ms};
    std::atomic<int> errors{};
    session.BindErrorCallback([&](const WebResult&) { ++errors; });
    session.Start();
    CHECK(WaitUntil([&] { return script.Updated() >= 4; }));
    session.Stop();
    CHECK(script.Registered() == 1);
    CHECK(errors == 1);
}

TEST_CASE("A public room stays listed when the last one was stopped first", "[web_service]") {
    // As Android does: register, then start
    OpenRoom room;
    Script script{.registers = {Success}, .updates = {Success}};
    Core::AnnounceMultiplayerSession session{std::make_unique<ScriptedBackend>(script), 1h};
    for (std::size_t rooms = 0; rooms < 2; ++rooms) {
        session.Stop();
        REQUIRE(session.Register().result_code == Code::Success);
        session.Start();
        CHECK(WaitUntil([&] { return script.Updated() == rooms + 1; }));
        // Only the rooms before this one
        CHECK(script.Deleted() == rooms);
    }
    CHECK(script.Registered() == 2);
}

TEST_CASE("Stopping a public room ends the wait for a retry", "[web_service]") {
    OpenRoom room;
    Script script{.registers = {Down}, .updates = {Success}};
    Core::AnnounceMultiplayerSession session{std::make_unique<ScriptedBackend>(script), 1h};
    session.Start();
    REQUIRE(WaitUntil([&] { return script.Registered() == 1; }));
    const auto start = std::chrono::steady_clock::now();
    session.Stop();
    CHECK(std::chrono::steady_clock::now() - start < 5s);
}

TEST_CASE("Accounts are verified once the service gives its key", "[web_service]") {
    const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key{EVP_RSA_gen(2048),
                                                                  &EVP_PKEY_free};
    REQUIRE(key);
    const std::string token{PlayerToken(Pem(key.get(), true))};
    const std::string public_key{Pem(key.get(), false)};

    httplib::Server server;
    std::atomic<int> requests{};
    std::atomic<int> status{404};
    std::atomic<bool> hang{};
    server.Get("/jwt/external/key.pem", [&](const httplib::Request&, httplib::Response& response) {
        ++requests;
        hang.wait(true);
        response.status = status;
        response.set_content(public_key, "text/plain");
    });
    const std::string url{fmt::format("http://127.0.0.1:{}", server.bind_to_any_port("127.0.0.1"))};
    std::jthread thread{[&] { server.listen_after_bind(); }};
    server.wait_until_ready();
    {
        // Closing the room ends the wait for a retry
        const auto start = std::chrono::steady_clock::now();
        {
            WebService::VerifyUserJWT verify{url, 1h};
        }
        CHECK(std::chrono::steady_clock::now() - start < 5s);
        CHECK(requests == 1);
    }
    {
        // And it doesn't wait for long when a retry gets no answer
        auto verify = std::make_unique<WebService::VerifyUserJWT>(url, 100ms);
        hang = true;
        CHECK(WaitUntil([&] { return requests >= 3; }));
        const auto start = std::chrono::steady_clock::now();
        verify.reset();
        CHECK(std::chrono::steady_clock::now() - start < 15s);
        hang = false;
        hang.notify_all();
    }
    const int before = requests;
    {
        WebService::VerifyUserJWT verify{url, 5ms};
        CHECK(verify.LoadUserData("uid", token).username.empty());
        CHECK(WaitUntil([&] { return requests >= before + 3; }));
        status = 503;
        CHECK(WaitUntil([&] { return requests >= before + 5; }));
        status = 200;
        CHECK(WaitUntil([&] { return verify.LoadUserData("uid", token).username == "player"; }));
        CHECK(verify.LoadUserData("another-uid", token).username.empty());
    }
    server.stop();
}

TEST_CASE("Closing a room ends a retry whose reply trickles in", "[web_service]") {
    std::atomic<int> requests{};
    std::atomic<bool> stop{};
    LocalService service;
    service.server.Get(
        "/jwt/external/key.pem", [&](const httplib::Request&, httplib::Response& response) {
            if (++requests == 1) {
                response.status = 503;
                return;
            }
            // 30 s for all of it, and never long without a byte
            response.set_content_provider(150, "text/plain",
                                          [&](std::size_t, std::size_t, httplib::DataSink& sink) {
                                              std::this_thread::sleep_for(200ms);
                                              return !stop && sink.write("x", 1);
                                          });
        });
    service.Start();
    auto verify = std::make_unique<WebService::VerifyUserJWT>(service.url, 5ms);
    CHECK(WaitUntil([&] { return requests >= 2; }));
    const auto start = std::chrono::steady_clock::now();
    verify.reset();
    CHECK(std::chrono::steady_clock::now() - start < 15s);
    stop = true;
}

TEST_CASE("Closing a room ends a retry whose reply never pauses", "[web_service]") {
    std::atomic<int> requests{};
    LocalService service;
    service.server.Get(
        "/jwt/external/key.pem", [&](const httplib::Request&, httplib::Response& response) {
            if (++requests == 1) {
                response.status = 503;
                return;
            }
            // Chunks of one byte with a long extension, which take longer to read than to send:
            // there is always more to read, and the body stays far from the size limit
            std::string chunks;
            for (int i = 0; i < 64; ++i) {
                chunks += "1;" + std::string(1000, 'x') + "\r\nx\r\n";
            }
            response.set_header("Transfer-Encoding", "chunked");
            response.set_content_provider(
                "text/plain", [chunks, end = std::chrono::steady_clock::now() + 30s](
                                  std::size_t, httplib::DataSink& sink) {
                    return std::chrono::steady_clock::now() < end &&
                           sink.write(chunks.data(), chunks.size());
                });
        });
    service.Start();
    auto verify = std::make_unique<WebService::VerifyUserJWT>(service.url, 5ms);
    CHECK(WaitUntil([&] { return requests >= 2; }));
    const auto start = std::chrono::steady_clock::now();
    verify.reset();
    CHECK(std::chrono::steady_clock::now() - start < 15s);
}

TEST_CASE("A key that can't be used is asked for again", "[web_service]") {
    const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key{EVP_RSA_gen(2048),
                                                                  &EVP_PKEY_free};
    REQUIRE(key);
    const std::string token{PlayerToken(Pem(key.get(), true))};
    const std::string public_key{Pem(key.get(), false)};
    // A public key too, but not for RS256
    const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> ec_key{EVP_EC_gen("P-256"),
                                                                     &EVP_PKEY_free};
    REQUIRE(ec_key);
    const std::string ec_public_key{Pem(ec_key.get(), false)};

    std::atomic<int> requests{};
    LocalService service;
    service.server.Get("/jwt/external/key.pem",
                       [&](const httplib::Request&, httplib::Response& response) {
                           const int request = ++requests;
                           // The first one is what the constructor asks for, the others a retry's
                           response.set_content(request == 1   ? "maintenance"
                                                : request == 2 ? public_key.substr(0, 100)
                                                : request == 3 ? ec_public_key
                                                               : public_key,
                                                "text/plain");
                       });
    service.Start();
    WebService::VerifyUserJWT verify{service.url, 5ms};
    CHECK(WaitUntil([&] { return verify.LoadUserData("uid", token).username == "player"; }));
    CHECK(requests == 4);
}

TEST_CASE("A room is listed while other requests are in flight", "[web_service]") {
    std::atomic<int> logins{};
    std::atomic<int> registers{};
    std::atomic<int> lists{};
    std::atomic<bool> updating{};
    std::atomic<bool> deleting{};
    std::atomic<bool> update_alone{};
    std::atomic<bool> delete_alone{};
    std::atomic<int> deleted{};
    // The first login expires once the first room is closed
    const auto expired = [&](const httplib::Request& request, httplib::Response& response) {
        if (deleting && request.get_header_value("Authorization") == "Bearer jwt-1") {
            response.status = 401;
            return true;
        }
        return false;
    };
    const auto wait_for = [](std::atomic<int>& count, int value) {
        for (int i = 0; i < 1000 && count < value; ++i) {
            std::this_thread::sleep_for(5ms);
        }
        return count >= value;
    };
    LocalService service;
    service.server.Post("/jwt/internal", [&](const httplib::Request&, httplib::Response& response) {
        response.set_content(fmt::format("jwt-{}", ++logins), "text/html");
    });
    service.server.Post(
        "/lobby", [&](const httplib::Request& request, httplib::Response& response) {
            ++registers;
            if (!expired(request, response)) {
                response.set_content(R"({"id":"room","externalGuid":"uid","address":"127.0.0.1",
                "name":"room","owner":"player","port":1,"preferredGameName":"","preferredGameId":0,
                "maxPlayers":4,"netVersion":1,"hasPassword":false})",
                                     "application/json");
            }
        });
    service.server.Get("/lobby", [&](const httplib::Request&, httplib::Response& response) {
        ++lists;
        response.set_content(R"({"rooms":[]})", "application/json");
    });
    service.server.Post("/lobby/room", [&](const httplib::Request&, httplib::Response& response) {
        updating = true;
        update_alone = !wait_for(lists, 1);
        response.set_content("{}", "application/json");
    });
    service.server.Delete("/lobby/room",
                          [&](const httplib::Request& request, httplib::Response& response) {
                              deleting = true;
                              if (!wait_for(registers, 2)) {
                                  delete_alone = true;
                              }
                              if (!expired(request, response)) {
                                  ++deleted;
                                  response.set_content("{}", "application/json");
                              }
                          });
    service.Start();

    const std::string old_url{Settings::values.web_api_url.GetValue()};
    const std::string old_username{Settings::values.eden_username.GetValue()};
    const std::string old_token{Settings::values.eden_token.GetValue()};
    SCOPE_EXIT {
        Settings::values.web_api_url = old_url;
        Settings::values.eden_username = old_username;
        Settings::values.eden_token = old_token;
    };
    Settings::values.web_api_url = service.url;
    Settings::values.eden_username = "listed-user";
    Settings::values.eden_token = "token";
    OpenRoom room;
    {
        Core::AnnounceMultiplayerSession session;
        REQUIRE(session.Register().result_code == Code::Success);
        session.Start();
        // As the lobby does while the room is announced
        CHECK(WaitUntil([&] { return updating.load(); }));
        session.GetRoomList();
        // And as closing the room and opening the next one do
        session.Stop();
        CHECK(WaitUntil([&] { return deleting.load(); }));
        CHECK(session.Register().result_code == Code::Success);
    }
    CHECK_FALSE(update_alone);
    CHECK_FALSE(delete_alone);
    CHECK(deleted == 1);
}

TEST_CASE("A room closed while it is being listed is taken off the list", "[web_service]") {
    // As Android does: leaving a room closes it first and stops its announcement next
    std::atomic<bool> hold{true};
    std::atomic<int> registers{};
    std::atomic<int> updates{};
    std::atomic<int> deletes{};
    LocalService service;
    service.server.Post("/jwt/internal", [](const httplib::Request&, httplib::Response& response) {
        response.set_content("jwt", "text/html");
    });
    service.server.Post("/lobby", [&](const httplib::Request&, httplib::Response& response) {
        if (++registers == 1) {
            response.status = 503;
            return;
        }
        // The retry
        hold.wait(true);
        response.set_content(R"({"id":"late","externalGuid":"uid","address":"127.0.0.1",
            "name":"room","owner":"player","port":1,"preferredGameName":"","preferredGameId":0,
            "maxPlayers":4,"netVersion":1,"hasPassword":false})",
                             "application/json");
    });
    service.server.Post("/lobby/late", [&](const httplib::Request&, httplib::Response& response) {
        ++updates;
        response.set_content("{}", "application/json");
    });
    service.server.Delete("/lobby/late", [&](const httplib::Request&, httplib::Response& response) {
        ++deletes;
        response.set_content("{}", "application/json");
    });
    service.Start();

    OpenRoom open_room;
    {
        Core::AnnounceMultiplayerSession session{
            std::make_unique<WebService::RoomJson>(service.url, "late-user", "token"), 5ms};
        session.Start();
        CHECK(WaitUntil([&] { return registers == 2; }));
        Network::GetRoom().lock()->Destroy();
        std::jthread leave{[&] { session.Stop(); }};
        std::this_thread::sleep_for(100ms);
        hold = false;
        hold.notify_all();
        leave.join();
        // Now, not when the session ends or the next room is created
        CHECK(WaitUntil([&] { return deletes == 1; }));
    }
    CHECK(registers == 2);
    CHECK(updates == 0);
    CHECK(deletes == 1);
}

TEST_CASE("An unlisted room is not announced when it follows a public one", "[web_service]") {
    // As Android does: leaving a room stops its announcement, and so does creating the next one
    struct Service {
        std::atomic<bool> hold{true}; ///< Whether updates wait for their answer
        std::atomic<int> updating{};
        std::atomic<int> requests{};
        std::atomic<int> deleted{};
        std::atomic<bool> listed_other{};

        void Release() {
            hold = false;
            hold.notify_all();
        }
    };
    class HeldBackend final : public AnnounceMultiplayerRoom::Backend {
    public:
        explicit HeldBackend(Service& service_) : service{service_} {}

        void SetRoomInformation(const std::string& name, const std::string&, const u16, const u32,
                                const u32, const bool, const AnnounceMultiplayerRoom::GameInfo&,
                                const std::vector<std::string>& = {}, bool = false,
                                bool = false) override {
            if (name != "room") {
                service.listed_other = true;
            }
        }
        void AddPlayer(const AnnounceMultiplayerRoom::Member&) override {}
        WebResult Update() override {
            ++service.requests;
            ++service.updating;
            service.hold.wait(true);
            return Success;
        }
        WebResult Register() override {
            ++service.requests;
            return Success;
        }
        void ClearPlayers() override {}
        AnnounceMultiplayerRoom::RoomList GetRoomList() override {
            return {};
        }
        void Delete() override {
            ++service.deleted;
        }

    private:
        Service& service;
    };

    OpenRoom open_room;
    const auto room = Network::GetRoom().lock();
    Service service;
    Core::AnnounceMultiplayerSession session{std::make_unique<HeldBackend>(service), 5ms};
    REQUIRE(session.Register().result_code == Code::Success);
    session.Start();
    const bool is_updating = WaitUntil([&] { return service.updating == 1; });

    // Leave while the update waits for its answer, then create the unlisted room in the background
    room->Destroy();
    std::atomic<bool> is_created{};
    std::jthread change{[&] {
        session.Stop();
        is_created = room->Create("unlisted", "", "127.0.0.1", 0, "", 4, "host", {}, nullptr, {});
    }};
    std::this_thread::sleep_for(100ms);
    const bool waited = !is_created;
    service.Release();
    change.join();

    CHECK(is_updating);
    CHECK(waited);
    REQUIRE(is_created);
    // Long enough for many updates, had the announcement gone on
    std::this_thread::sleep_for(200ms);
    CHECK(room->GetState() == Network::Room::State::Open);
    CHECK_FALSE(session.IsRunning());
    CHECK(service.requests == 2);
    CHECK(service.deleted == 1);
    CHECK_FALSE(service.listed_other);
}
