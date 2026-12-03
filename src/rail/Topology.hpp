#pragma once
// Physical track topology (docs/railway-world-architecture-spec.md §7.2): nodes, edges, the
// ports where edge ends meet a node, and per port the transitions a train may make through
// the node. A transition may require switch states (all of them: AND); in every combination of
// switch states at most one transition from a port is active, which build() checks.
//
// Built once and then read only. Edge e has ports 2e (its start) and 2e + 1 (its end).
#include "rail/Handle.hpp"
#include "util/Expected.hpp"

#include <span>
#include <vector>

namespace ots::rail {

enum class EdgeEnd : u8 { Start, End };
// Forward runs an edge from its start to its end.
enum class Direction : u8 { Forward, Backward };

struct TrackPosition {
    EdgeHandle edge;
    double offset = 0.0; // m from the edge's start
};
struct DirectedTrackPosition {
    TrackPosition at;
    Direction dir = Direction::Forward;
};

// A move onto an edge and the way it is run.
struct Step {
    EdgeHandle edge;
    Direction dir = Direction::Forward;
    friend bool operator==(const Step&, const Step&) = default;
};

struct SwitchCond {
    SwitchHandle sw;
    u8 state = 0;
};

class Topology {
public:
    struct Edge {
        NodeHandle from, to; // the nodes at its start and its end
        double length = 0.0;
    };
    struct Port {
        EdgeHandle edge;
        EdgeEnd end = EdgeEnd::Start;
        NodeHandle node;
    };
    struct Transition {
        PortHandle from, to; // entering the node through `from`, leaving it through `to`
        u32 firstCond = 0, condCount = 0;
    };
    enum class NextStatus : u8 {
        Ok,
        End,          // no transition active: a buffer stop, or a facing switch set against it
        InvalidState, // the switch states are missing or out of range
    };
    struct Next {
        NextStatus status = NextStatus::End;
        Step step;
    };

    class Builder {
    public:
        NodeHandle addNode();
        // Adds the edge and its two ports.
        EdgeHandle addEdge(NodeHandle from, NodeHandle to, double length);
        SwitchHandle addSwitch(u8 states);
        [[nodiscard]] static PortHandle port(EdgeHandle e, EdgeEnd end) { return PortHandle(e.index() * 2 + (end == EdgeEnd::End ? 1 : 0)); }
        void addTransition(PortHandle from, PortHandle to, std::span<const SwitchCond> conditions = {});
        // Checks the topology (handles, conditions, one active transition per port and switch
        // state combination) and returns it, or every problem found.
        Expected<Topology> build();

    private:
        std::vector<Edge> edges_;
        u32 nodes_ = 0;
        std::vector<u8> switches_;
        struct Pending {
            PortHandle from, to;
            std::vector<SwitchCond> conditions;
        };
        std::vector<Pending> transitions_;
    };

    [[nodiscard]] std::size_t nodeCount() const { return nodeCount_; }
    [[nodiscard]] std::size_t edgeCount() const { return edges_.size(); }
    [[nodiscard]] std::size_t portCount() const { return ports_.size(); }
    [[nodiscard]] std::size_t switchCount() const { return switchStates_.size(); }
    [[nodiscard]] const Edge& edge(EdgeHandle e) const { return edges_[e.index()]; }
    [[nodiscard]] const Port& port(PortHandle p) const { return ports_[p.index()]; }
    [[nodiscard]] u8 switchStates(SwitchHandle s) const { return switchStates_[s.index()]; }
    // The port a train running edge e in direction d leaves it through.
    [[nodiscard]] static PortHandle exitPort(EdgeHandle e, Direction d) { return Builder::port(e, d == Direction::Forward ? EdgeEnd::End : EdgeEnd::Start); }
    [[nodiscard]] std::span<const Transition> transitionsFrom(PortHandle p) const;
    [[nodiscard]] std::span<const SwitchCond> conditions(const Transition& t) const;
    // The edge a train running edge e in direction d runs onto past its end, as the switches
    // are set (`states`: one per switch).
    [[nodiscard]] Next next(EdgeHandle e, Direction d, std::span<const u8> states) const;

private:
    std::size_t nodeCount_ = 0;
    std::vector<Edge> edges_;
    std::vector<Port> ports_;
    std::vector<u8> switchStates_;      // number of states per switch
    std::vector<Transition> transitions_; // sorted by `from`
    std::vector<u32> firstTransition_;  // per port, and one past the last
    std::vector<SwitchCond> conditions_;
};

} // namespace ots::rail
