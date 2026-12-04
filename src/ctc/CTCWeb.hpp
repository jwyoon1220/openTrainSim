#pragma once
// The CTC in a web browser (웹 관제반, docs/ctc.md): a page served by the game
// (net::HTTPServer) that draws the board and sends the dispatcher's clicks back.
//
//  * World mode: the compiled railway's schematic (world::WorldControl): track free / occupied /
//    in a set route, signals by aspect, switches, platforms, trains; a click on an entry signal
//    sets its next route, on a switch throws it.
//  * A route: its signalled blocks along rail 0 (occupied, aspect, the dispatcher's order),
//    stations, switches, trains; a block's buttons give orders (출발 허가, 보류, 정지, 서행, 해제), a
//    switch's click throws it.
//
//  * Trains: every train alike — driven here, driven by another player, AI — in a list beside
//    the board (number, kind, state, kilometre post, speed, order) and on the board; a click on
//    one gives it an order (정지, 출발 보류, 출발 허가, 서행 30, 해제: TrainOrder). In multiplayer
//    the order goes to every game (the driver's HUD shows it, the AI trains obey it everywhere).
//
// GET /: the page; GET /api/layout, /api/state: JSON; POST /api/signal?i=, /api/switch?i=,
// /api/dispatch?i=&order=, /api/train?key=&order=. In multiplayer only a dispatcher's game takes orders (through the
// server). Bound to 127.0.0.1 unless [ctc] webBind says otherwise.
#include "net/HTTPServer.hpp"
#include "sim/World.hpp"

#include <functional>
#include <memory>
#include <string>

namespace ots {

namespace net {
class SessionClient;
}
namespace world {
struct WorldRun;
}

class CTCWeb {
public:
    // null: could not listen (logged). `world` null: a route.
    static std::unique_ptr<CTCWeb> start(const std::string& bindAddress, unsigned short port, Simulation& sim, world::WorldRun* world,
                                         net::SessionClient* session, std::function<void(std::string)> say);
    void poll() { server_->poll(); }
    [[nodiscard]] unsigned short port() const { return server_->port(); }

    // The answers (also for ots_check, without sockets).
    [[nodiscard]] net::HTTPServer::Response answer(const net::HTTPServer::Request& r);

private:
    CTCWeb(Simulation& sim, world::WorldRun* world, net::SessionClient* session, std::function<void(std::string)> say)
        : sim_(sim), world_(world), session_(session), say_(std::move(say)) {}
    [[nodiscard]] std::string layoutJSON() const;
    [[nodiscard]] std::string stateJSON() const;
    std::string act(const std::string& what, const std::string& query);
    [[nodiscard]] std::string trainName(const std::string& key) const;
    Simulation& sim_;
    world::WorldRun* world_;
    net::SessionClient* session_;
    std::function<void(std::string)> say_;
    std::unique_ptr<net::HTTPServer> server_;
    std::string message_;
};

} // namespace ots
