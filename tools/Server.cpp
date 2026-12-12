// ots_server: dedicated multiplayer server (QUIC + TLS 1.3 + ECH).
//   ots_server [--port 9300] [--bind addr] [--name host.name] [--identity dir] [--password pw]
//              [--route route.csv] [--max-players n]
// Prints the invite link (address, certificate fingerprint, ECH config). Console commands:
//   hold <section> | proceed <section> | stop <section> | clear <section> | limit <section> <km/h> | quit
#include "net/Session.hpp"
#include "route/WorldRoute.hpp"
#include "util/Platform.hpp"

#include "phx/core/Log.hpp"

#include <atomic>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <thread>

#include "phx/host/Host.hpp"

using namespace ots;

// The dedicated server's entry: run() of the OtsServer module under phxboot (headless), or main()
// of the plain executable.
int otsServerMain(int argc, const char* const* argv) {
    net::ServerOptions opt;
    std::string name = "ots.invalid", identityDir, routeFile;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string_view a = argv[i];
        const char* v = argv[i + 1];
        if (a == "--port") opt.port = u16(std::atoi(v));
        else if (a == "--bind") opt.bindAddress = v;
        else if (a == "--name") name = v;
        else if (a == "--identity") identityDir = v;
        else if (a == "--password") opt.password = v;
        else if (a == "--route") routeFile = v;
        else if (a == "--max-players") opt.maxPlayers = std::size_t(std::atoi(v));
        else return std::cerr << "unknown option " << a << '\n', 1;
    }
    if (const char* pw = std::getenv("OTS_SERVER_PASSWORD"); pw && opt.password.empty()) opt.password = pw; // keeps it out of ps
    if (!routeFile.empty()) {
        if (isWorldFile(routeFile)) { // a compiled world: infraHash + drive, as the drivers compute it
            const auto h = worldRouteHash(routeFile);
            if (!h) return phx::log::error("{}", h.error()), 1;
            opt.routeHash = *h;
        } else {
            opt.routeHash = net::fileHash(routeFile);
        }
        if (!opt.routeHash) return phx::log::error("{}: cannot read", routeFile), 1;
    }
    const std::filesystem::path dir = identityDir.empty() ? executableDir() / "server" : std::filesystem::path(identityDir);
    auto id = net::ServerIdentity::loadOrCreate(dir, name);
    if (!id) return phx::log::error("identity: {}", id.error()), 1;
    auto server = net::SessionServer::start(*id, opt);
    if (!server) return phx::log::error("{}", server.error()), 1;
    (*server)->onLog = [](std::string_view s) { phx::log::info("{}", s); };
    const net::ServerPin pin{opt.bindAddress.empty() ? "<this-host>" : opt.bindAddress, (*server)->port(), name, id->fingerprint(), id->echConfigList()};
    phx::log::info("ots_server on UDP {} (QUIC, TLS 1.3, ECH){}", (*server)->port(), opt.password.empty() ? ", open" : ", password");
    phx::log::info("invite: {}", net::inviteLink(pin));

    std::mutex m;
    std::vector<std::string> commands;
    std::atomic<bool> quit = false;
    std::thread console([&] {
        for (std::string line; !quit && std::getline(std::cin, line);) {
            std::lock_guard lock(m);
            commands.push_back(line);
        }
    });
    console.detach();
    while (!quit) {
        (*server)->poll(5);
        if (const PhxKernelApi* k = phx::host::kernel(); k && k->shutdownRequested()) quit = true; // (e.g. phxctl shutdown)
        std::vector<std::string> todo;
        {
            std::lock_guard lock(m);
            todo.swap(commands);
        }
        for (const std::string& line : todo) {
            std::istringstream in(line);
            std::string cmd;
            u32 section = 0;
            in >> cmd >> section;
            if (cmd == "quit") quit = true;
            else if (cmd == "hold") (*server)->dispatch(section, DispatchOrder::Hold);
            else if (cmd == "proceed") (*server)->dispatch(section, DispatchOrder::Proceed);
            else if (cmd == "stop") (*server)->dispatch(section, DispatchOrder::Stop);
            else if (cmd == "clear") (*server)->dispatch(section, DispatchOrder::None);
            else if (cmd == "limit") {
                double kmh = 0;
                in >> kmh;
                (*server)->dispatch(section, DispatchOrder::None, kmh > 0 ? std::optional(kmh / 3.6) : std::nullopt);
            } else if (!cmd.empty()) phx::log::warn("commands: hold|proceed|stop|clear <section>, limit <section> <km/h>, quit");
        }
    }
    return 0;
}

#ifndef OTS_APP_MODULE
int main(int argc, char** argv) { return otsServerMain(argc, argv); }
#endif
