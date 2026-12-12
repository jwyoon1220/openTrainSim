#include "render/DynamicScene.hpp"

#include "bve/MeshBuilder.hpp"
#include "cab/Cab.hpp"
#include "ctc/ControlCenter.hpp"
#include "phx/core/Log.hpp"
#include "render/SceneStreamer.hpp"
#include "route/ScreenDoors.hpp"
#include "sim/World.hpp"
#include "world/WorldScene.hpp"

#include <algorithm>
#include <cmath>

namespace ots {

namespace {

// Camera-relative 3×4 transform and per-instance parameters.
GPUInstance makeInstance(const glm::dmat3& r, const glm::dvec3& t, glm::vec2 shift, f32 brightness) {
    GPUInstance g;
    g.row0 = glm::vec4(f32(r[0][0]), f32(r[1][0]), f32(r[2][0]), f32(t.x));
    g.row1 = glm::vec4(f32(r[0][1]), f32(r[1][1]), f32(r[2][1]), f32(t.y));
    g.row2 = glm::vec4(f32(r[0][2]), f32(r[1][2]), f32(r[2][2]), f32(t.z));
    // openBVE texture shift scrolls a repeating texture: keep the offset in [0, 1) (precision)
    // and have the shader repeat even when the material samples clamped (UVs inside 0..1, as
    // digit strips are: "Number.csv" shifted by 0.1 per digit)
    const glm::vec2 wrapped = shift - glm::floor(shift);
    // w: 1 = sample repeating (shifted); + 2 = sheltered (the cab: no rain or snow on it)
    g.params = glm::vec4(wrapped, brightness, shift != glm::vec2(0.0f) ? 1.0f : 0.0f);
    g.prev = glm::vec4(0.0f);
    return g;
}

glm::dmat3 carRotation(const CarPose& c, bool reversed) { return reversed ? glm::dmat3(-c.X, c.Y, -c.Z) : glm::dmat3(c.X, c.Y, c.Z); }

} // namespace

void DynamicScene::setCab(const Cab* cab) {
    cab_ = cab;
    if (!cab) return;
    cabBodyAnim_.assign(cab->bodies().size(), {});
    cabElementAnim_.assign(cab->elementCount(), {});
}

// ---------------------------------------------------------------- gathering

void DynamicScene::gather(const Simulation& sim, const Inputs& in) {
    in_ = &in;
    cascades_ = in.cascades;
    backfaceCulling_ = in.backfaceCulling;
    stats_ = {};
    items_.clear();
    rayItems_.clear();
    ScriptContext ctx(sim);
    gatherRoute(sim, ctx);
    gatherWorld();
    gatherPlayerTrain(sim, ctx);
    gatherOtherTrains(sim, ctx);
    gatherControlCenter();
    if (std::exchange(pick_, false)) logPick(in.view);
    in_ = nullptr;
}

void DynamicScene::gatherRoute(const Simulation& sim, ScriptContext& ctx) {
    // static placements are the GPU scene's (SceneStreamer); here only the animated ones
    const Route& route = sim.route;
    if (route.blocks.empty()) return;
    const FrameView& v = in_->view;
    const double d = v.viewDistance;
    const int b0 = route.blockAt(v.trackPosition - d - 50.0), b1 = route.blockAt(v.trackPosition + d + 300.0);
    ctx.trainObject = false;
    for (int b = b0; b <= b1; ++b) {
        const RouteBlock& blk = route.blocks[std::size_t(b)];
        if (glm::length(blk.origin - v.camera) > d + 1500.0) continue;
        for (const u32 pi : in_->streamer.animatedIn(b)) {
            const Placement& p = route.placements[pi];
            ctx.trackPosition = b * route.blockLength + p.trackOffset;
            ctx.section = p.section;
            emitAnimated(p.object, glm::dmat3(glm::mat3_cast(p.rot)), blk.origin + glm::dvec3(p.pos), routeAnim_[pi], ctx, {});
            ++stats_.placementsVisible;
        }
    }
    // forget the animation state of placements long out of range
    if (v.frame % 120 == 0) std::erase_if(routeAnim_, [&](const auto& kv) { return kv.second.lastFrame + 600 < v.frame; });
}

void DynamicScene::gatherWorld() {
    // static placements are the GPU scene's; signal heads change with their aspect, screen door
    // leaves slide with their platform's doors
    if (!world_) return;
    const FrameView& v = in_->view;
    world_->forEach([&](const world::ScenePlacement& p) {
        if (p.door) {
            if (glm::length(p.position - v.camera) > v.viewDistance + 50.0) return;
            const double open = worldDoors_ ? std::clamp(worldDoors_(p.door->platform), 0.0, 1.0) : 0.0;
            emitStatic(p.object, p.rotation, p.position + p.rotation[2] * (double(p.door->dir) * psd::kTravel * open), {});
            ++stats_.placementsVisible;
            return;
        }
        if (!p.signal || glm::length(p.position - v.camera) > v.viewDistance + 200.0) return;
        emitStatic(world_->signalObject(*p.signal, worldAspect_ ? worldAspect_(*p.signal) : 0), p.rotation, p.position, {});
        ++stats_.placementsVisible;
    });
}

void DynamicScene::gatherPlayerTrain(const Simulation& sim, ScriptContext& ctx) {
    if (!sim.playerOnTrack()) return; // a spectator: no train of their own
    const TrainSim& t = *sim.train;
    const TrainDef& def = t.def();
    const FrameView& v = in_->view;
    if (carAnim_.size() != def.cars.size()) carAnim_.assign(def.cars.size(), {});
    if (prevCarPos_.size() != def.cars.size()) prevCarPos_.clear();
    ctx.trainObject = true;
    ctx.section.reset();
    const int driver = t.driverCarIndex(); // the driven end (changes with 운전실 교대)
    for (std::size_t i = 0; i < def.cars.size(); ++i) {
        const CarPose& c = t.cars[i];
        Emit e;
        e.motion = prevCarPos_.empty() ? glm::dvec3(0.0) : prevCarPos_[i] - c.position;
        ctx.car = int(i);
        ctx.trackPosition = 0.5 * (c.frontAxle + c.rearAxle);
        const bool eyeInside = v.interior && int(i) == driver;
        // the car the eye is in is not drawn, but its body still shades the cab (light through
        // the windows)
        if ((!eyeInside || in_->cabSunlight) && def.cars[i].exterior != kNoObject) {
            Emit body = e;
            body.mask = eyeInside ? kCaster : u8(kView | kCaster);
            body.traced = !eyeInside; // (the car around the eye would close the GI probes in)
            emit(def.cars[i].exterior, carRotation(c, def.cars[i].reversed), c.position, carAnim_[i], ctx, body);
        }
        if (!eyeInside) continue;
        // the cab around the eye: no weather on it
        const CarPose f = t.driverFrame();
        const glm::dmat3 crot(f.X, f.Y, f.Z);
        Emit cab = e;
        cab.sheltered = true;
        cab.brightness = sim.cabBrightness();
        if (cab_) {
            for (std::size_t k = 0; k < cab_->bodies().size(); ++k) emit(cab_->bodies()[k], crot, c.position, cabBodyAnim_[k], ctx, cab);
            for (std::size_t k = 0; k < cab_->elementCount(); ++k) {
                const auto [er, et] = cab_->elementPose(k);
                Emit element = cab;
                if (int(k) == cab_->hovered()) element.brightness = cab.brightness * 1.6f + 0.15f; // highlight under the mouse
                emit(cab_->elementObject(k), crot * er, c.position + crot * et, cabElementAnim_[k], ctx, element);
            }
        } else if (def.cab != kNoObject) {
            emit(def.cab, crot, c.position, cabAnim_, ctx, cab);
        }
    }
    prevCarPos_.resize(def.cars.size());
    for (std::size_t i = 0; i < def.cars.size(); ++i) prevCarPos_[i] = t.cars[i].position;
}

void DynamicScene::gatherOtherTrains(const Simulation& sim, ScriptContext& ctx) {
    ctx.trainObject = true;
    ctx.section.reset();
    if (traffic_.size() != sim.traffic.size()) traffic_.resize(sim.traffic.size());
    const FrameView& v = in_->view;
    for (std::size_t k = 0; k < sim.traffic.size(); ++k) {
        const TrainSim& t = sim.traffic[k].train();
        // a whole train beyond the view distance: not looked at car by car (a timetable's many
        // trains, their animation scripts run every frame, were a third of a debug frame)
        const bool seen = sim.traffic[k].active() && !t.cars.empty() &&
                          glm::length(t.cars[t.cars.size() / 2].position - v.camera) < v.viewDistance + 0.5 * t.length() + 100.0;
        if (seen) emitTrainCars(t, traffic_[k], ctx);
        else traffic_[k].prev.clear();
    }
    // other players' trains (multiplayer)
    std::erase_if(playerTrains_, [&](const auto& kv) { return !std::ranges::any_of(sim.players, [&](const PlayerTrain& p) { return p.id == kv.first; }); });
    for (const PlayerTrain& p : sim.players)
        if (p.present) emitTrainCars(*p.train, playerTrains_[p.id], ctx);
    ctx.train = nullptr;
    ctx.car = 0;
}

void DynamicScene::emitTrainCars(const TrainSim& t, TrainState& ts, ScriptContext& ctx) {
    const TrainDef& def = t.def();
    if (ts.cars.size() != def.cars.size()) ts.cars.assign(def.cars.size(), {});
    if (ts.prev.size() != def.cars.size()) ts.prev.clear();
    ctx.train = &t;
    for (std::size_t i = 0; i < def.cars.size(); ++i) {
        if (def.cars[i].exterior == kNoObject) continue;
        const CarPose& c = t.cars[i];
        Emit e;
        e.motion = ts.prev.empty() ? glm::dvec3(0.0) : ts.prev[i] - c.position;
        e.traced = true;
        ctx.car = int(i);
        ctx.trackPosition = 0.5 * (c.frontAxle + c.rearAxle);
        emit(def.cars[i].exterior, carRotation(c, def.cars[i].reversed), c.position, ts.cars[i], ctx, e);
    }
    ts.prev.resize(def.cars.size());
    for (std::size_t i = 0; i < def.cars.size(); ++i) ts.prev[i] = t.cars[i].position;
}

void DynamicScene::gatherControlCenter() {
    if (!ctc_) return;
    const RigidPose& f = ctc_->frame();
    Emit e;
    e.mask = kView; // lit by its own lamps: the roof casts no sun shadow into the room
    // the whole room at once: out of view (driving elsewhere) its thousands of board items are not
    // looked at one by one. The radius only grows (a frame's new spread shows from the next).
    const FrameView& v = in_->view;
    if (ctcRadius_ > 0.0 && (glm::length(f.position - v.camera) > v.viewDistance + ctcRadius_ || !v.visible(f.position, f32(ctcRadius_)))) return;
    for (const ctc::Drawable& d : ctc_->drawables()) {
        ctcRadius_ = std::max(ctcRadius_, glm::length(d.pose.position) + 10.0); // (+ the largest item's size)
        if (d.object == kNoObject) continue;
        e.brightness = d.brightness;
        emitStatic(d.object, f.rotation * d.pose.rotation, f.position + f.rotation * d.pose.position, e);
    }
}

void DynamicScene::emit(ObjectId id, const glm::dmat3& rot, const glm::dvec3& pos, AnimState& st, ScriptContext& ctx, const Emit& e) {
    if (id == kNoObject) return;
    if (lib_[id].kind == ObjectKind::Animated) emitAnimated(id, rot, pos, st, ctx, e);
    else emitStatic(id, rot, pos, e);
}

void DynamicScene::emitStatic(ObjectId id, const glm::dmat3& rot, const glm::dvec3& pos, const Emit& e, glm::vec2 shift) {
    const FrameView& v = in_->view;
    const GPUMesh* mesh = meshes_.drawable(id, v.frame, v.priority(pos));
    if (!mesh || mesh->draws.empty()) return;
    if (e.traced && glm::distance(pos, v.camera) < 600.0) {
        const GPUInstance r = makeInstance(rot, pos - v.camera, {}, 1.0f);
        rayItems_.push_back({id, r.row0, r.row1, r.row2});
    }
    u8 flags = 0;
    if ((e.mask & kView) && v.visible(pos, mesh->radius)) flags |= kView;
    if ((e.mask & kCaster) && !cascades_.empty() && casterVisible(pos, mesh->radius + glm::length(mesh->center))) flags |= kCaster;
    if (!flags) return;
    const glm::dvec3 rel = pos - v.camera;
    GPUInstance inst = makeInstance(rot, rel, shift, e.brightness);
    if (e.sheltered) inst.params.w += 2.0f;
    // previous camera-relative position − current: the camera's motion plus the object's own
    inst.prev = glm::vec4(glm::vec3(v.prev.valid ? v.cameraMotion() + e.motion : glm::dvec3(0.0)), 0.0f);
    items_.push_back({id, mesh, inst, f32(glm::length(rel + rot * glm::dvec3(mesh->center))), 0, flags});
}

bool DynamicScene::casterVisible(const glm::dvec3& centre, f32 radius) const {
    const glm::vec3 c(centre - in_->view.camera);
    const f32 r = std::max(radius, 0.5f);
    for (const ShadowCascade& sc : cascades_) {
        const f32 z = glm::dot(c - sc.center, sc.lightZ);
        if (z - r <= sc.radius && sc.covers(c, r)) return true; // nothing beyond the slice can shade it
    }
    return false;
}

void DynamicScene::emitAnimated(ObjectId id, const glm::dmat3& rot, const glm::dvec3& pos, AnimState& st, ScriptContext& ctx, const Emit& e) {
    const FrameView& v = in_->view;
    const AnimatedDef* def = meshes_.animated(id, v.frame, v.priority(pos));
    if (!def) return;
    const double dt = in_->dt;
    st.lastFrame = v.frame;
    if (st.parts.size() != def->parts.size()) st.parts.assign(def->parts.size(), {});
    ctx.position = pos;
    ++stats_.animatedEvaluated;
    for (std::size_t i = 0; i < def->parts.size(); ++i) {
        const AnimatedPart& part = def->parts[i];
        PartState& ps = st.parts[i];
        if (part.isStatic()) {
            if (!ps.init) ps.init = true, ps.state = 0, ps.offset = part.position;
        } else {
            ps.timer += dt;
            if (!ps.init || part.refreshRate <= 0.0f || ps.timer >= part.refreshRate) {
                const double edt = !ps.init ? 0.0 : (part.refreshRate > 0.0f ? ps.timer : dt);
                ps.timer = 0.0;
                auto run = [&](const std::shared_ptr<Function>& f, int slot) {
                    f->lastResult = ps.last[slot];
                    return ps.last[slot] = f->evaluate(ctx, edt);
                };
                ps.state = part.stateFn ? int(std::lround(run(part.stateFn, 0))) : 0;
                glm::vec3 t = part.position;
                for (int k = 0; k < 3; ++k)
                    if (part.translateFn[k]) t += part.translateDir[k] * f32(run(part.translateFn[k], 1 + k));
                ps.offset = t;
                for (int k = 0; k < 3; ++k)
                    if (part.rotateFn[k]) run(part.rotateFn[k], 4 + k);
                glm::vec2 sh(0.0f);
                for (int k = 0; k < 2; ++k)
                    if (part.textureShiftFn[k]) sh += part.textureShiftDir[k] * f32(run(part.textureShiftFn[k], 7 + k));
                ps.shift = sh;
            }
            // rotation, optionally damped (a spring stepped at 240 Hz), every frame
            glm::mat3 r(1.0f);
            bool any = false;
            for (int k = 0; k < 3; ++k) {
                if (!part.rotateFn[k]) continue;
                const double target = ps.last[4 + k];
                const DampingSpec& dmp = part.rotateDamping[k];
                if (dmp.enabled() && ps.init) {
                    const double w = dmp.frequency, z = dmp.ratio;
                    for (double rem = std::min(dt, 0.25); rem > 0.0;) {
                        const double h = std::min(rem, 1.0 / 240.0);
                        ps.angVel[k] += (w * w * (target - ps.angle[k]) - 2.0 * z * w * ps.angVel[k]) * h;
                        ps.angle[k] += ps.angVel[k] * h;
                        rem -= h;
                    }
                } else {
                    ps.angle[k] = target;
                    ps.angVel[k] = 0.0;
                }
                r = axisRotation(part.rotateDir[k], f32(ps.angle[k])) * r; // X first, then Y, then Z
                any = true;
            }
            ps.rot = any ? r : glm::mat3(1.0f);
            ps.init = true;
        }
        if (ps.state < 0 || ps.state >= int(part.states.size())) continue;
        const ObjectId obj = part.states[std::size_t(ps.state)];
        if (obj == kNoObject) continue;
        emitStatic(obj, rot * glm::dmat3(ps.rot), pos + rot * glm::dvec3(ps.offset), e, ps.shift);
    }
}

void DynamicScene::logPick(const FrameView& v) const {
    const f32 t = std::tan(0.5f * v.fovY);
    const glm::dvec3 ray = glm::normalize(v.Z + v.X * double(pickU_ * t * v.aspect) + v.Y * double(pickV_ * t));
    std::vector<std::pair<double, std::string>> hits;
    for (const Item& it : items_) {
        const glm::dvec3 c(it.instance.row0.w, it.instance.row1.w, it.instance.row2.w);
        const double along = glm::dot(c, ray), off = glm::length(c - ray * along);
        if (along > 30.0 && off < it.mesh->radius && it.mesh->radius < 80.0) hits.push_back({along, lib_[it.object].path.string()});
    }
    std::ranges::sort(hits);
    for (std::size_t i = 0; i < hits.size() && i < 12; ++i) log::info("pick {:.1f} m: {}", hits[i].first, hits[i].second);
}

// ---------------------------------------------------------------- laying out

// Groups items by object, in order of each object's first appearance (= file / placement
// order, like openBVE's draw order), instances in gather order inside a group: a counting sort,
// O(n), stable, no hashing. objectGroup_ is indexed by ObjectId and stamped per frame, so it is
// never cleared. Stable throughout: coplanar faces (decals, the same object placed twice) always
// resolve the same way instead of swapping every frame; as in openBVE, the later-drawn of two
// equal-depth faces wins (GREATER_OR_EQUAL on reverse-Z).
void DynamicScene::groupByObject() {
    ++groupStamp_;
    u32 groups = 0;
    groupStart_.clear();
    for (Item& it : items_) {
        if (it.object >= objectGroup_.size()) objectGroup_.resize(std::max<std::size_t>(it.object + 1, objectGroup_.size() * 2), {0u, 0u});
        auto& g = objectGroup_[it.object];
        if (g.first != groupStamp_) {
            g = {groupStamp_, groups++};
            groupStart_.push_back(0);
        }
        it.group = g.second;
        ++groupStart_[g.second];
    }
    u32 sum = 0;
    for (u32& c : groupStart_) c = std::exchange(sum, sum + c);
    sorted_.resize(items_.size());
    for (const Item& it : items_) sorted_[groupStart_[it.group]++] = it;
    items_.swap(sorted_);
}

const DynamicDraws& DynamicScene::layOut() {
    groupByObject();
    DynamicDraws& out = draws_;
    std::vector<GPUInstance>& instances = out.instances;
    instances.clear();
    instances.reserve(items_.size() * 2);
    opaque_.clear(), blended_.clear();
    for (auto& v : shadow_) v.clear();

    // instances list by list: the main view, then each shadow cascade; each (object, material)
    // of a list is one instanced draw over a contiguous range
    for (std::size_t i = 0; i < items_.size();) {
        std::size_t j = i;
        while (j < items_.size() && items_[j].group == items_[i].group) ++j;
        const GPUMesh& mesh = *items_[i].mesh;
        group_.clear();
        for (std::size_t k = i; k < j; ++k)
            if (items_[k].flags & kView) group_.push_back(u32(k));
        if (!group_.empty()) {
            const u32 first = u32(instances.size()), count = u32(group_.size());
            for (const u32 k : group_) instances.push_back(items_[k].instance);
            for (const GPUDraw& d : mesh.draws) {
                const AlphaMode m = materials_.mode(d.material);
                // translucent (not additive): its opaque texels first, with depth (openBVE smooth mode)
                if (m != AlphaMode::Additive) opaque_.push_back({&d, first, count, 0.0f, m});
                if (m == AlphaMode::Blend || m == AlphaMode::Additive)
                    for (u32 n = 0; n < count; ++n) blended_.push_back({&d, first + n, 1, items_[group_[n]].distance, m});
            }
        }
        for (std::size_t c = 0; c < cascades_.size(); ++c) {
            const u32 first = u32(instances.size());
            for (std::size_t k = i; k < j; ++k) {
                const Item& it = items_[k];
                if (!(it.flags & kCaster)) continue;
                const glm::vec3 centre(it.instance.row0.w, it.instance.row1.w, it.instance.row2.w);
                if (cascades_[c].covers(centre, it.mesh->radius + glm::length(it.mesh->center))) instances.push_back(it.instance);
            }
            const u32 count = u32(instances.size()) - first;
            if (!count) continue;
            for (const GPUDraw& d : mesh.draws)
                if (materials_.mode(d.material) != AlphaMode::Additive) shadow_[c].push_back({&d, first, count, 0.0f, AlphaMode::Opaque});
        }
        i = j;
    }

    // translucent: back to front (equal distances keep gather order), then runs of the same
    // draw over consecutive instances merged into one instanced draw (instances rasterise in
    // order, so back-to-front holds)
    for (Cmd& c : blended_) c.key = std::lround(c.distance * 1000.0f);
    std::ranges::stable_sort(blended_, std::greater{}, &Cmd::key);
    if (!blended_.empty()) {
        std::size_t w = 0;
        for (std::size_t r = 1; r < blended_.size(); ++r) {
            Cmd& last = blended_[w];
            const Cmd& c = blended_[r];
            if (c.draw == last.draw && c.mode == last.mode && c.firstInstance == last.firstInstance + last.count) ++last.count;
            else blended_[++w] = c;
        }
        blended_.resize(w + 1);
    }

    // every draw reads its instance through a GPUDrawInstance (as the GPU scene's do): one per
    // instance of each command, the command's firstInstance pointing at its first
    std::vector<GPUDrawInstance>& drawInsts = out.drawInstances;
    drawInsts.clear();
    auto remap = [&](Cmd& c) {
        const u32 at = u32(drawInsts.size());
        for (u32 k = 0; k < c.count; ++k) drawInsts.push_back({(c.firstInstance + k) | kDynamicInstance, c.draw->material, 0});
        c.firstInstance = at;
    };
    for (Cmd& c : opaque_) remap(c);
    for (Cmd& c : blended_) remap(c);
    for (auto& list : shadow_)
        for (Cmd& c : list) remap(c);

    // the indirect commands, one list per pipeline
    out.commands.clear();
    auto emitList = [&](DynamicDraws::List list, const std::vector<Cmd>& cmds, auto&& keep) {
        out.lists[list].first = u32(out.commands.size());
        for (const Cmd& c : cmds)
            if (keep(c)) out.commands.push_back({c.draw->indexCount, c.count, c.draw->firstIndex, i32(c.draw->vertexOffset), c.firstInstance});
        out.lists[list].count = u32(out.commands.size()) - out.lists[list].first;
    };
    const auto twoSided = [&](const Cmd& c) { return c.draw->doubleSided || !backfaceCulling_; };
    emitList(DynamicDraws::Opaque, opaque_, [&](const Cmd& c) { return !twoSided(c); });
    emitList(DynamicDraws::OpaqueTwoSided, opaque_, twoSided);
    // one-sided translucent faces tell the shader (bit 31 of the material: back faces discarded)
    for (const Cmd& c : blended_)
        if (!twoSided(c))
            for (u32 k = 0; k < c.count; ++k) drawInsts[c.firstInstance + k].material |= 0x80000000u;
    emitList(DynamicDraws::Translucent, blended_, [](const Cmd&) { return true; });
    for (u32 k = 0; k < DynamicDraws::kCascades; ++k) emitList(DynamicDraws::List(DynamicDraws::Shadow0 + k), shadow_[k], [](const Cmd&) { return true; });
    return out;
}

} // namespace ots
