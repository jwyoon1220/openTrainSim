#pragma once
// The macroscopic railway network (docs/railway-world-architecture-spec.md §7.1, §9.1): facilities
// (stations, yards, junctions …) with a geographic position, the links between them, and railway
// lines as resources of their own. Authored without any detailed track; it says which
// facilities are known or intended to be connected, never that a train can run there (the
// detailed track graph decides that).
//
// macro.json: { "facilities": [ { "id", "uuid", "type"?, "position": { "lla": [lat°, lon°, h m] },
//                                 "accuracyM"?, "existence"?, "verification"? } ],
//               "links": [ { "id" (a section), "uuid", "a", "b", "lengthM"?, "detail"?, "verification"? } ] }
// lines.json: { "lines": [ { "id", "uuid", "kind": main|branch|connector, "parent"?,
//                            "facilities": [ … ], "connections": [ { "line", "facility", "port"? } ],
//                            "traversal"?: [ edge addresses ], "service"?: [ … ],
//                            "references"?: [ { "id", "unit": m|km, "origin"? } ] } ] }
// A line's references are its linear referencing systems (§9.2); their intervals come from the
// detailed track (references.json of facilities and sections, rail::LRS).
#include "content/Address.hpp"
#include "util/JSON.hpp"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace ots::content {

struct Facility {
    Address id;
    std::string uuid;
    double lat = 0.0, lon = 0.0, height = 0.0; // WGS84 degrees, ellipsoidal metres
    double accuracyM = 0.0;                    // declared horizontal uncertainty (0: unknown)
    std::string existence = "existing";        // existing, under_construction, planned, closed, demolished, fictional
    std::string verification = "unverified";   // unverified, community_checked, surveyed (spec §10)
};

struct MacroLink {
    Address id; // a `section` resource
    std::string uuid;
    Address a, b;
    std::optional<double> lengthM;
    std::optional<Address> detail;
    std::string verification = "unverified";
};

struct RailwayLine {
    Address id;
    std::string uuid;
    std::string kind; // main, branch, connector
    std::optional<Address> parent;
    std::vector<Address> facilities;
    struct Connection {
        Address line, facility;
        std::optional<Address> port;
    };
    std::vector<Connection> connections;
    std::vector<Address> traversal; // detailed edge addresses (checked once the detailed track exists)
    std::vector<std::string> service;
    struct Reference {
        std::string id;           // identifier, unique within the line
        std::string unit = "km";  // m or km: the unit of its chainages
        std::optional<Address> origin;
    };
    std::vector<Reference> references;
    // The lines it connects (derived from `connections`, not stored).
    [[nodiscard]] std::vector<Address> connects() const;
};

struct MacroNetwork {
    std::vector<Facility> facilities;
    std::vector<MacroLink> links;
    std::vector<RailwayLine> lines;
};

struct Report {
    std::vector<std::string> errors, warnings;
    [[nodiscard]] bool ok() const { return errors.empty(); }
};

// Reads one package's macro.json / lines.json into `net` (`where` names the file in messages).
// Shape errors (missing fields, bad addresses) go to the report; the item is skipped.
void readMacro(const JSON& j, const std::string& where, MacroNetwork& net, Report& report);
void readLines(const JSON& j, const std::string& where, MacroNetwork& net, Report& report);

// Checks the whole network without any detailed track (§7.1, §9.1).
void validate(const MacroNetwork& net, Report& report);

// Geodesic distance on the WGS84 ellipsoid (Vincenty's inverse formula), metres.
[[nodiscard]] double geodesicDistance(double lat1, double lon1, double lat2, double lon2);

// GeoJSON (RFC 7946) of the facilities (points) and links (straight lines between them), for a
// look in a GIS tool.
// `name`: display names (i18n::Catalog) for a "name" property; none: left out.
[[nodiscard]] std::string toGeoJSON(const MacroNetwork& net, const std::function<std::string(const Address&)>& name = {});

[[nodiscard]] bool isUuid(std::string_view s);

} // namespace ots::content
