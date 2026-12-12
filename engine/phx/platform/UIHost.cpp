#include "phx/platform/UIHost.hpp"

#include "phx/platform/UIInput.hpp"
#include "phx/profile/Profiler.hpp"
#include "phx/ui/Font.hpp"

#include <GLFW/glfw3.h>

#include <algorithm>


namespace phx {

namespace {
using Clock = std::chrono::steady_clock;
u64 nsSince(Clock::time_point t) { return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t).count()); }
} // namespace

UIHost::UIHost(ui::Theme theme, bool threaded) : ui_(theme), dwm_(std::make_unique<ui::Compositor>(ui_)), threaded_(threaded) {}

UIHost::~UIHost() { stop(); }

void UIHost::stop() {
    if (!running_) return;
    {
        std::lock_guard lock(mutex_);
        quit_ = true;
    }
    wake_.notify_all();
    thread_.join();
    running_ = false;
    quit_ = false;
}

void UIHost::start(std::function<void()> onThreadStart) {
    if (!threaded_ || running_) return;
    {
        std::lock_guard lock(mutex_);
        routing_ = routing();
        accumY0_ = 0, accumY1_ = ui::FontAtlas::kSize; // the first snapshot carries the whole atlas
        atlasGeneration_ = ui::fonts().generation();
    }
    running_ = true;
    thread_ = std::thread([this, f = std::move(onThreadStart)]() mutable { loop(std::move(f)); });
}

// ---------------------------------------------------------------- Supervisor side

void UIHost::run(std::function<void(ui::UI&)> fn) {
    if (!running_) return fn(ui_);
    {
        std::lock_guard lock(mutex_);
        if (!posted_) oldestPost_ = Clock::now(), posted_ = true;
        commands_.push_back(std::move(fn));
    }
    wake_.notify_one();
}

void UIHost::setScreenSize(f32 w, f32 h) {
    if (screenW_ == w && screenH_ == h) return; // (only a change wakes the UI)
    screenW_ = w, screenH_ = h;
    run([w, h](ui::UI& u) { u.setScreenSize(w, h); });
}

void UIHost::toSupervisor(std::function<void()> fn) {
    if (!running_) return fn();
    std::lock_guard lock(mutex_);
    toSupervisor_.push_back(std::move(fn));
}

void UIHost::drainSupervisor() {
    if (!running_) return;
    std::vector<std::function<void()>> work;
    {
        std::lock_guard lock(mutex_);
        work.swap(toSupervisor_);
    }
    for (auto& f : work) f();
}

bool UIHost::input(const InputEvent& e) {
    if (!running_) return ui_.anyWindowVisible() && feedUi(ui_, e);
    if (e.type == InputEvent::Type::Move || e.type == InputEvent::Type::Button) mouseX_ = f32(e.x), mouseY_ = f32(e.y);
    std::lock_guard lock(mutex_);
    if (!routing_.any) return false;
    const bool taken = routes(e);
    // every mouse event goes to the UI (hover, the end of a drag); keys only those it takes
    if (taken || (e.type != InputEvent::Type::Key && e.type != InputEvent::Type::Char)) {
        if (!posted_) oldestPost_ = Clock::now(), posted_ = true;
        inputs_.push_back(e);
        wake_.notify_one();
    }
    return taken;
}

bool UIHost::routes(const InputEvent& e) const {
    const Routing& r = routing_;
    switch (e.type) {
    case InputEvent::Type::Char: return r.keyboard;
    case InputEvent::Type::Key:
        if (r.keyboard) return true;
        if (!e.down) return false;
        if (e.code == GLFW_KEY_TAB) return r.frontWindow;
        if (e.code == GLFW_KEY_ESCAPE) return r.popup || r.frontClosable;
        return false;
    default: break;
    }
    if (r.capture) return true;
    if (r.popup && r.popupRect.contains(mouseX_, mouseY_)) return true;
    for (const Routing::Area& a : r.areas) {
        if (a.rect.contains(mouseX_, mouseY_)) return true;
        if (a.modal) return true; // (nothing below a modal window takes the mouse)
    }
    return false;
}

bool UIHost::wantsMouse() const {
    if (!running_) return ui_.wantsMouse();
    std::lock_guard lock(mutex_);
    const Routing& r = routing_;
    if (r.capture || r.popup) return true;
    for (const Routing::Area& a : r.areas)
        if (a.rect.contains(mouseX_, mouseY_) || a.modal) return true;
    return false;
}

bool UIHost::wantsKeyboard() const {
    if (!running_) return ui_.wantsKeyboard();
    std::lock_guard lock(mutex_);
    return routing_.keyboard;
}

bool UIHost::anyWindowVisible() const {
    if (!running_) return ui_.anyWindowVisible();
    std::lock_guard lock(mutex_);
    return routing_.any;
}

void UIHost::update(f64 dt) {
    if (running_) return;
    const auto t0 = Clock::now();
    if (dwm_->update(dt)) ++publishes_;
    inlineBuildNs_ += nsSince(t0), ++inlineFrames_;
}

std::shared_ptr<const UIFrame> UIHost::frame() {
    std::lock_guard lock(mutex_);
    if (published_) taken_ = published_->sequence;
    return published_;
}

UIHostStats UIHost::stats() const {
    UIHostStats s;
    s.threaded = threaded_;
    s.publishes = publishes_, s.wakes = wakes_;
    if (threaded_) {
        s.buildMs = wakes_ ? double(buildNs_) * 1e-6 / double(wakes_) : 0.0;
        s.latencyMs = latencyCount_ ? double(latencyNs_) * 1e-6 / double(latencyCount_) : 0.0;
        s.latencyMaxMs = double(latencyMaxNs_) * 1e-6;
    } else {
        s.buildMs = inlineFrames_ ? double(inlineBuildNs_) * 1e-6 / double(inlineFrames_) : 0.0;
    }
    return s;
}

// ---------------------------------------------------------------- UI thread

void UIHost::loop(std::function<void()> onThreadStart) {
    if (onThreadStart) onThreadStart();
    auto last = Clock::now();
    work(0.0); // the first snapshot at once (what was made inline before the start)
    std::unique_lock lock(mutex_);
    for (;;) {
        // asleep until something is posted, or until a window held back by its interval is due
        const f64 due = dwm_->nextDue();
        const auto ready = [this] { return quit_ || !commands_.empty() || !inputs_.empty(); };
        if (due < 0.0) wake_.wait(lock, ready);
        else wake_.wait_for(lock, std::chrono::duration<f64>(std::max(due, 0.001)), ready);
        if (quit_) break;
        lock.unlock();
        const auto now = Clock::now();
        const f64 dt = std::chrono::duration<f64>(now - last).count();
        last = now;
        work(dt);
        lock.lock();
    }
}

void UIHost::work(f64 dt) {
    PHX_PROFILE_SCOPE("UIHost::work");
    const auto t0 = Clock::now();
    ++wakes_;
    std::vector<std::function<void(ui::UI&)>> commands;
    std::vector<InputEvent> inputs;
    Clock::time_point posted{};
    bool hadPost = false;
    {
        std::lock_guard lock(mutex_);
        commands.swap(commands_), inputs.swap(inputs_);
        posted = oldestPost_, hadPost = posted_, posted_ = false;
    }
    for (auto& c : commands) c(ui_);
    for (const InputEvent& e : inputs) feedUi(ui_, e);
    const bool changed = dwm_->update(dt);
    { // what the Supervisor routes input by from now on
        Routing r = routing();
        std::lock_guard lock(mutex_);
        routing_ = std::move(r);
    }
    if (changed || !published_ || ui::fonts().generation() != atlasGeneration_) publish();
    buildNs_ += nsSince(t0);
    if (hadPost) {
        const u64 l = nsSince(posted);
        latencyNs_ += l, ++latencyCount_;
        u64 m = latencyMaxNs_;
        while (l > m && !latencyMaxNs_.compare_exchange_weak(m, l)) {}
    }
}

void UIHost::publish() {
    PHX_PROFILE_SCOPE("UIHost::publish");
    auto f = std::make_shared<UIFrame>();
    f->composition = dwm_->output();
    // the atlas rows the renderer has not got: what changed since the last snapshot it took
    // (everything again if it missed one), the whole atlas after the atlas was cleared
    ui::FontAtlas& fonts = ui::fonts();
    const ui::FontAtlas::Band band = fonts.takeDirty();
    const u64 last = sequence_;
    if (fonts.generation() != atlasGeneration_) {
        atlasGeneration_ = fonts.generation();
        accumY0_ = 0, accumY1_ = ui::FontAtlas::kSize;
    } else {
        if (last > 0 && taken_ == last) accumY0_ = accumY1_ = 0; // (the last one, with every row so far, was taken)
        if (!band.empty()) {
            if (accumY1_ <= accumY0_) accumY0_ = band.y0, accumY1_ = band.y1;
            else accumY0_ = std::min(accumY0_, band.y0), accumY1_ = std::max(accumY1_, band.y1);
        }
    }
    if (accumY1_ > accumY0_) {
        f->atlas.y0 = accumY0_, f->atlas.y1 = accumY1_;
        const std::size_t from = std::size_t(accumY0_) * ui::FontAtlas::kSize, n = std::size_t(accumY1_ - accumY0_) * ui::FontAtlas::kSize;
        f->atlas.texels.assign(fonts.pixels() + from, fonts.pixels() + from + n);
    }
    f->sequence = ++sequence_;
    {
        std::lock_guard lock(mutex_);
        published_ = std::move(f);
    }
    ++publishes_;
}

UIHost::Routing UIHost::routing() const {
    Routing r;
    const auto& order = ui_.stacking();
    for (auto i = order.rbegin(); i != order.rend(); ++i) {
        const ui::WindowState* s = *i;
        if (!s->widget || !s->widget->visible() || has(s->flags, ui::WindowFlags::NoInput)) continue;
        r.areas.push_back({s->widget->bounds(), s->widget->modal()});
        r.any = true;
    }
    r.capture = ui_.capturing();
    r.popup = ui_.popupOpen();
    r.popupRect = ui_.popupRect();
    r.keyboard = ui_.wantsKeyboard();
    r.frontWindow = ui_.hasFrontWindow();
    r.frontClosable = ui_.frontWindowClosable();
    r.any = r.any || ui_.anyWindowVisible();
    return r;
}

} // namespace phx
