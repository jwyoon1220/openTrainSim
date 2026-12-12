#include "phx/ui/UI.hpp"
#include "phx/executive/ObjectManager.hpp"
#include "phx/profile/Profiler.hpp"
#include "phx/ui/Compositor.hpp"
#include "phx/ui/Font.hpp"

#include <algorithm>
#include <cmath>

namespace phx::ui {
namespace {
Window *containingWindow(Component *c) {
    while (c && !dynamic_cast<Window *>(c))
        c = c->parent();
    return dynamic_cast<Window *>(c);
}
bool isInteractive(Component *component) {
    for (Component *current = component; current; current = current->parent()) {
        if (!current->visible() || !current->enabled()) {
            return false;
        }
    }
    return component != nullptr;
}
UI *gCurrent = nullptr;
executive::ObjectCounters *windowCounters() {
    static executive::ObjectCounters *c = [] {
        auto &om = executive::ObjectManager::get();
        om.registerType(PHX_KIND_WINDOW, "Window", "ui");
        return &om.counters(PHX_KIND_WINDOW);
    }();
    return c;
}
LayerType defaultLayer(WindowRole r) {
    switch (r) {
    case WindowRole::Overlay: return LayerType::Overlay;
    case WindowRole::Native: return LayerType::Base;
    default: return LayerType::Window;
    }
}
} // namespace

UI::UI(Theme theme) : theme_(theme), table_(PHX_KIND_WINDOW, windowCounters()) {
    if (!gCurrent)
        gCurrent = this;
}
UI::~UI() {
    // windows first (their nodes, native windows), then the rest
    std::vector<HWindow> all;
    for (WindowState *w : order_)
        if (!w->parent.value)
            all.push_back(w->handle);
    for (HWindow h : all)
        destroyWindow(h);
    legacy_.reset();
    if (gCurrent == this)
        gCurrent = nullptr;
}
UI *UI::current() {
    return gCurrent;
}
void UI::setCurrent(UI *ui) {
    gCurrent = ui;
}

// ---------------------------------------------------------------- lifecycle

UI::Entry *UI::entry(HWindow h) const {
    auto *p = table_.get(h.value);
    return p ? p->get() : nullptr;
}
bool UI::windowValid(HWindow h) const {
    return table_.valid(h.value);
}
const WindowState *UI::windowState(HWindow h) const {
    Entry *e = entry(h);
    return e ? &e->state : nullptr;
}
Window *UI::widgetWindow(HWindow h) const {
    Entry *e = entry(h);
    return e ? e->widget.get() : nullptr;
}
HWindow UI::focusedWindow() const {
    Window *w = containingWindow(focus_);
    return w ? w->handle_ : HWindow{};
}
u32 UI::addListener(std::function<void(HWindow, WindowEvent)> f) {
    listeners_.emplace_back(nextListener_, std::move(f));
    return nextListener_++;
}
void UI::removeListener(u32 id) {
    std::erase_if(listeners_, [id](const auto &l) { return l.first == id; });
}
void UI::notify(HWindow h, WindowEvent e) {
    for (auto &l : listeners_)
        l.second(h, e);
}
void UI::setNativeBackend(NativeBackend b) {
    native_ = std::move(b);
}
void UI::attachTree(Component &c) {
    c.owner_ = this;
    if (auto *container = dynamic_cast<Container *>(&c))
        for (const auto &child : container->children())
            attachTree(*child);
}

HWindow UI::createWindow(const WindowDesc &d, PhxResult *result) {
    PHX_PROFILE_SCOPE("WindowManager::createWindow");
    PhxResult dummy;
    PhxResult &r = result ? *result : dummy;
    // validate
    Entry *parent = d.parent.value ? entry(d.parent) : nullptr;
    if ((d.parent.value && !parent) || (d.role == WindowRole::Popup && !parent)) {
        r = d.parent.value ? PHX_E_STALE_HANDLE : PHX_E_INVALID_ARGUMENT;
        return {};
    }
    if (!(d.width >= 0 && d.height >= 0) || !std::isfinite(d.x) || !std::isfinite(d.y) ||
        (d.role == WindowRole::Overlay && !d.paint) || !(d.opacity >= 0.0f && d.opacity <= 1.0f)) {
        r = PHX_E_INVALID_ARGUMENT;
        return {};
    }
    if (d.role == WindowRole::Native && !native_.attach) {
        r = PHX_E_UNSUPPORTED;
        return {};
    }
    // the object and its handle
    auto owned = std::make_unique<Entry>();
    Entry &e = *owned;
    const PhxHandle raw = table_.create(std::move(owned));
    if (raw == PHX_HANDLE_INVALID) {
        r = PHX_E_EXHAUSTED;
        return {};
    }
    const HWindow h{raw};
    WindowState &s = e.state;
    s.handle = h;
    s.parent = d.parent;
    s.role = d.role;
    s.layer = d.layer.value_or(defaultLayer(d.role));
    s.flags = d.flags;
    s.title = d.title;
    s.opacity = d.opacity;
    s.updateInterval = d.updateInterval;
    s.paint = d.paint;
    Rect b{d.x, d.y, d.width, d.height};
    if (d.role == WindowRole::Popup)
        b.x += parent->state.widget ? parent->state.widget->bounds().x : parent->state.bounds.x,
            b.y += parent->state.widget ? parent->state.widget->bounds().y : parent->state.bounds.y;
    if (has(d.flags, WindowFlags::FillScreen))
        b = {0, 0, screen_.w, screen_.h};
    s.bounds = b;
    // the platform's part (may fail: then nothing of the window stays)
    if (d.role == WindowRole::Native) {
        if (const PhxResult nr = native_.attach(h, d); nr != PHX_OK) {
            table_.destroy(raw);
            r = nr;
            return {};
        }
    }
    if (d.role == WindowRole::TopLevel || d.role == WindowRole::Popup) {
        e.widget = std::make_unique<Window>(d.title);
        Window &w = *e.widget;
        w.handle_ = h;
        attachTree(w);
        w.setInsets({theme_.titleHeight, 0, 0, 0});
        w.content().setInsets({theme_.padding, theme_.padding, theme_.padding, theme_.padding});
        w.content().setLayout(std::make_unique<BoxLayout>(Axis::Y, theme_.padding / 2));
        w.setClosable(has(d.flags, WindowFlags::Closable));
        w.setModal(has(d.flags, WindowFlags::Modal));
        w.setResizable(has(d.flags, WindowFlags::Resizable));
        w.bounds_ = b;
        w.layoutDirty_ = true;
        w.visible_ = has(d.flags, WindowFlags::Visible);
        s.widget = &w;
    }
    e.sequence = ++sequence_;
    order_.push_back(&s);
    restack();
    // the composition node (the DWM listens)
    notify(h, WindowEvent::Created);
    r = PHX_OK;
    return h;
}

PhxResult UI::destroyWindow(HWindow h) {
    PHX_PROFILE_SCOPE("WindowManager::destroyWindow");
    Entry *e = entry(h);
    if (!e)
        return PHX_E_STALE_HANDLE;
    // children first
    std::vector<HWindow> children;
    for (WindowState *w : order_)
        if (w->parent.value == h.value)
            children.push_back(w->handle);
    for (HWindow c : children)
        destroyWindow(c);
    // input routing: hover, capture, focus, the drop-down
    if (e->widget)
        windowHidden(*e->widget);
    // its composition node, then the object and the handle
    notify(h, WindowEvent::Destroyed);
    if (e->state.role == WindowRole::Native && native_.detach)
        native_.detach(h);
    std::erase(order_, &e->state);
    ++stackingRevision_;
    table_.destroy(h.value); // (the widgets go with the entry)
    return PHX_OK;
}

void UI::setVisible(Entry &e, bool v) {
    if (e.state.visible() == v)
        return;
    e.state.flags = v ? e.state.flags | WindowFlags::Visible : e.state.flags & ~WindowFlags::Visible;
    if (e.widget && e.widget->visible_ != v) {
        e.widget->visible_ = v;
        if (!v)
            windowHidden(*e.widget);
    }
    if (v)
        e.state.dirty = e.state.dirty | InvalidationFlags::Content; // (hidden windows were not built)
    ++stackingRevision_;
    notify(e.state.handle, v ? WindowEvent::Shown : WindowEvent::Hidden);
}
PhxResult UI::showWindow(HWindow h) {
    Entry *e = entry(h);
    if (!e)
        return PHX_E_STALE_HANDLE;
    setVisible(*e, true);
    return PHX_OK;
}
PhxResult UI::hideWindow(HWindow h) {
    Entry *e = entry(h);
    if (!e)
        return PHX_E_STALE_HANDLE;
    setVisible(*e, false);
    // a hidden parent hides its popups
    for (WindowState *w : order_)
        if (w->parent.value == h.value && w->role == WindowRole::Popup)
            hideWindow(w->handle);
    return PHX_OK;
}
PhxResult UI::moveWindow(HWindow h, f32 x, f32 y) {
    Entry *e = entry(h);
    if (!e)
        return PHX_E_STALE_HANDLE;
    if (!std::isfinite(x) || !std::isfinite(y))
        return PHX_E_INVALID_ARGUMENT;
    const Rect b = e->widget ? e->widget->bounds() : e->state.bounds;
    const f32 dx = x - b.x, dy = y - b.y;
    if (dx == 0 && dy == 0)
        return PHX_OK;
    if (e->widget)
        e->widget->translateTree(dx, dy);
    e->state.bounds.x = x, e->state.bounds.y = y;
    e->state.movedX += dx, e->state.movedY += dy;
    e->state.dirty = e->state.dirty | InvalidationFlags::Transform;
    // popups travel with their parent
    for (WindowState *w : order_)
        if (w->parent.value == h.value && w->role == WindowRole::Popup) {
            const Rect pb = w->widget ? w->widget->bounds() : w->bounds;
            moveWindow(w->handle, pb.x + dx, pb.y + dy);
        }
    return PHX_OK;
}
PhxResult UI::resizeWindow(HWindow h, f32 width, f32 height) {
    Entry *e = entry(h);
    if (!e)
        return PHX_E_STALE_HANDLE;
    if (!(width >= 0 && height >= 0))
        return PHX_E_INVALID_ARGUMENT;
    e->state.bounds.w = width, e->state.bounds.h = height;
    if (e->widget) {
        const Rect b = e->widget->bounds();
        e->widget->setBounds({b.x, b.y, width, height}); // (relayout through revalidate)
    }
    e->state.dirty = e->state.dirty | InvalidationFlags::Layout | InvalidationFlags::Content | InvalidationFlags::Surface;
    return PHX_OK;
}
PhxResult UI::setWindowTitle(HWindow h, std::string title) {
    Entry *e = entry(h);
    if (!e)
        return PHX_E_STALE_HANDLE;
    e->state.title = title;
    if (e->state.role == WindowRole::Native && native_.setTitle)
        native_.setTitle(h, title);
    if (e->widget)
        e->widget->setTitle(std::move(title));
    return PHX_OK;
}
PhxResult UI::setWindowOpacity(HWindow h, f32 opacity) {
    Entry *e = entry(h);
    if (!e)
        return PHX_E_STALE_HANDLE;
    if (!(opacity >= 0.0f && opacity <= 1.0f))
        return PHX_E_INVALID_ARGUMENT;
    if (e->state.opacity != opacity)
        e->state.opacity = opacity, e->state.dirty = e->state.dirty | InvalidationFlags::Transform;
    return PHX_OK;
}
PhxResult UI::setWindowFocus(HWindow h) {
    Entry *e = entry(h);
    if (!e)
        return PHX_E_STALE_HANDLE;
    if (!e->widget || !e->state.visible())
        return PHX_E_BUSY;
    bringToFront(*e->widget);
    std::vector<Component *> list;
    collectFocusable(*e->widget, list);
    setFocus(list.empty() ? nullptr : list.front());
    return PHX_OK;
}
PhxResult UI::setWindowUpdateInterval(HWindow h, f64 seconds) {
    Entry *e = entry(h);
    if (!e)
        return PHX_E_STALE_HANDLE;
    if (!(seconds >= 0.0))
        return PHX_E_INVALID_ARGUMENT;
    e->state.updateInterval = seconds;
    return PHX_OK;
}
PhxResult UI::setWindowFlags(HWindow h, WindowFlags set, WindowFlags clear) {
    Entry *e = entry(h);
    if (!e)
        return PHX_E_STALE_HANDLE;
    const WindowFlags before = e->state.flags;
    WindowFlags f = (before | set) & ~clear;
    const bool visible = has(f, WindowFlags::Visible);
    f = has(before, WindowFlags::Visible) ? f | WindowFlags::Visible : f & ~WindowFlags::Visible; // (setVisible below)
    e->state.flags = f;
    if (e->widget) {
        e->widget->setClosable(has(f, WindowFlags::Closable));
        e->widget->setModal(has(f, WindowFlags::Modal));
        e->widget->setResizable(has(f, WindowFlags::Resizable));
    }
    if (has(f, WindowFlags::FillScreen))
        e->state.bounds = {0, 0, screen_.w, screen_.h};
    if ((u32(before) ^ u32(f)) & u32(WindowFlags::Surface | WindowFlags::FillScreen))
        e->state.dirty = e->state.dirty | InvalidationFlags::Content | InvalidationFlags::Surface;
    if (visible != has(before, WindowFlags::Visible))
        visible ? showWindow(h) : hideWindow(h);
    return PHX_OK;
}
PhxResult UI::invalidateWindow(HWindow h, InvalidationFlags what) {
    Entry *e = entry(h);
    if (!e)
        return PHX_E_STALE_HANDLE;
    if (has(what, InvalidationFlags::Layout) && e->widget)
        e->widget->layoutDirty_ = true;
    e->state.dirty = e->state.dirty | what;
    return PHX_OK;
}
void UI::clearDirty(HWindow h) {
    if (Entry *e = entry(h))
        e->state.dirty = InvalidationFlags::None, e->state.movedX = e->state.movedY = 0;
}
void UI::invalidateAll(InvalidationFlags what) {
    for (WindowState *w : order_) {
        if (has(what, InvalidationFlags::Layout) && w->widget)
            w->widget->layoutDirty_ = true;
        w->dirty = w->dirty | what;
    }
}
void UI::widgetDirty(Component &root, InvalidationFlags what) {
    if (auto *w = dynamic_cast<Window *>(&root); w && w->handle_.value)
        if (Entry *e = entry(w->handle_))
            e->state.dirty = e->state.dirty | what;
}
void UI::widgetMoved(Window &w, f32 x, f32 y) {
    if (const Entry *e = entry(w.handle_); e && has(e->state.flags, WindowFlags::Movable))
        moveWindow(w.handle_, x, y);
}

// bottom to top: layer, then the order windows came to the front
void UI::restack() {
    std::stable_sort(order_.begin(), order_.end(), [this](const WindowState *a, const WindowState *b) {
        if (a->layer != b->layer)
            return a->layer < b->layer;
        return entry(a->handle)->sequence < entry(b->handle)->sequence;
    });
    ++stackingRevision_;
}

// ---------------------------------------------------------------- adapters

Window &UI::addWindow(std::string title, bool resizable) {
    WindowDesc d;
    d.title = std::move(title);
    d.flags = WindowFlags::Visible | WindowFlags::Closable | WindowFlags::Movable | (resizable ? WindowFlags::Resizable : WindowFlags::None);
    const HWindow h = createWindow(d);
    return *widgetWindow(h);
}
bool UI::build(std::vector<Vertex> &out) {
    if (!legacy_)
        legacy_ = std::make_unique<Compositor>(*this, Compositor::Options{.surfaces = false});
    if (!legacy_->update(0.0))
        return false;
    out = legacy_->output().vertices;
    ++revision_;
    return true;
}

void UI::setScreenSize(f32 w, f32 h) {
    if (screen_.w != w || screen_.h != h) {
        screen_ = {w, h};
        for (WindowState *s : order_)
            if (has(s->flags, WindowFlags::FillScreen))
                s->bounds = {0, 0, w, h};
        invalidateAll(InvalidationFlags::Layout | InvalidationFlags::Content);
    }
}
Window *UI::frontWindow() const {
    for (auto i = order_.rbegin(); i != order_.rend(); ++i)
        if ((*i)->widget && (*i)->widget->visible())
            return (*i)->widget;
    return nullptr;
}
// The pointer reaches the windows above the topmost visible modal one (and that one).
Component *UI::hit(f32 x, f32 y) const {
    for (auto i = order_.rbegin(); i != order_.rend(); ++i) {
        Window *w = (*i)->widget;
        if (!w || has((*i)->flags, WindowFlags::NoInput))
            continue;
        if (Component *h = w->hitTest(x, y))
            return h;
        if (w->visible() && w->modal())
            return nullptr;
    }
    return nullptr;
}
void UI::bringToFront(Window &w) {
    Entry *e = entry(w.handle_);
    if (!e)
        return;
    const auto top = std::find_if(order_.rbegin(), order_.rend(), [&](const WindowState *s) { return s->layer == e->state.layer; });
    if (top != order_.rend() && *top == &e->state)
        return;
    e->sequence = ++sequence_;
    // its popups stay above it
    for (WindowState *s : order_)
        if (s->parent.value == w.handle_.value && s->role == WindowRole::Popup)
            entry(s->handle)->sequence = ++sequence_;
    restack();
}
void UI::setFocus(Component *c) {
    if (c && (!c->focusable() || !c->visible() || !c->enabled()))
        c = nullptr;
    if (focus_ == c)
        return;
    if (focus_) {
        focus_->focused_ = false;
        focus_->onFocusLost();
    }
    focus_ = c;
    if (focus_) {
        focus_->focused_ = true;
        focus_->onFocusGained();
    }
}

bool UI::mouseMove(f32 x, f32 y) {
    mouseX_ = x;
    mouseY_ = y;
    Component *next = popup_ && popupRect_.contains(x, y) ? popup_ : hit(x, y);
    if (next != hover_) {
        if (hover_)
            hover_->onMouseExit();
        hover_ = next;
        if (hover_)
            hover_->onMouseEnter();
    }
    if (popup_) {
        int nextHover = -1;
        if (popupRect_.contains(x, y)) {
            nextHover = popupFirst_ + static_cast<int>((y - popupRect_.y) / theme_.rowHeight);
            if (nextHover >= static_cast<int>(popup_->items_.size()))
                nextHover = -1;
        }
        if (nextHover != popupHover_) {
            popupHover_ = nextHover;
            popupDirty_ = true;
        }
    }
    if (capture_)
        capture_->onMouseDrag(x, y);
    else if (hover_)
        hover_->onMouseMove(x, y);
    return wantsMouse();
}
bool UI::popupHit(f32 x, f32 y, bool select) {
    if (!popup_ || !popupRect_.contains(x, y))
        return false;
    const int index = popupFirst_ + static_cast<int>((y - popupRect_.y) / theme_.rowHeight);
    if (select && index >= 0 && index < static_cast<int>(popup_->items_.size())) {
        if (popup_->itemEnabled(index))
            popup_->setSelectedIndex(index);
        closePopup();
    }
    return true;
}
bool UI::mouseButton(MouseButton b, bool down) {
    if (down && popup_) {
        if (popupHit(mouseX_, mouseY_, true))
            return true;
        closePopup();
    }
    if (down) {
        Component *target = hit(mouseX_, mouseY_);
        // a press outside a popup window (and its parent's popups' parent) hides it
        Window *pressed = target ? containingWindow(target) : nullptr;
        for (WindowState *s : std::vector<WindowState *>(order_))
            if (s->role == WindowRole::Popup && s->visible() && s->widget != pressed)
                hideWindow(s->handle);
        if (!target)
            return false;
        if (Window *w = containingWindow(target))
            bringToFront(*w);
        setFocus(target);
        capture_ = target;
        target->onMousePress(b, mouseX_, mouseY_);
        return true;
    }
    if (!capture_)
        return hit(mouseX_, mouseY_) != nullptr;
    Component *target = capture_;
    capture_ = nullptr;
    target->onMouseRelease(b, mouseX_, mouseY_);
    return true;
}
bool UI::mouseWheel(f32 a) {
    if (popup_) {
        const int visibleRows = static_cast<int>(popupRect_.h / theme_.rowHeight);
        const int maximum = std::max(0, static_cast<int>(popup_->items_.size()) - visibleRows);
        popupFirst_ = std::clamp(popupFirst_ + (a < 0 ? 1 : -1), 0, maximum);
        popupHover_ = -1;
        popupDirty_ = true;
        return true;
    }
    Component *c = hit(mouseX_, mouseY_);
    if (!c)
        return false;
    c->onMouseWheel(a);
    return true;
}
void UI::collectFocusable(Component &c, std::vector<Component *> &out) {
    if (!c.visible() || !c.enabled())
        return;
    if (c.focusable())
        out.push_back(&c);
    if (auto *p = dynamic_cast<Container *>(&c))
        for (const auto &child : p->children())
            collectFocusable(*child, out);
}
void UI::cycleFocus(bool reverse) {
    Window *w = frontWindow();
    if (!w)
        return;
    std::vector<Component *> list;
    collectFocusable(*w, list);
    if (list.empty())
        return;
    auto it = std::find(list.begin(), list.end(), focus_);
    std::size_t n = it == list.end()
                        ? (reverse ? list.size() - 1 : 0)
                        : (static_cast<std::size_t>(it - list.begin()) + (reverse ? list.size() - 1 : 1)) % list.size();
    setFocus(list[n]);
}
bool UI::key(Key k, bool down, bool shift, bool ctrl) {
    if (k == Key::Tab && down) {
        cycleFocus(shift);
        return frontWindow() != nullptr;
    }
    if (k == Key::Escape && down) {
        if (popup_)
            closePopup();
        else if (Window *w = frontWindow(); w && w->closable())
            w->close();
        else
            return false;
        return true;
    }
    if (!wantsKeyboard())
        return false;
    focus_->onKey(k, down, shift, ctrl);
    return true;
}
bool UI::character(u32 c) {
    if (!wantsKeyboard())
        return false;
    focus_->onChar(c);
    return true;
}
bool UI::wantsMouse() const {
    return capture_ || popup_ || hit(mouseX_, mouseY_);
}
bool UI::wantsKeyboard() const {
    return isInteractive(focus_) && containingWindow(focus_) != nullptr;
}
bool UI::frontWindowClosable() const {
    const Window *w = frontWindow();
    return w && w->closable();
}
bool UI::anyWindowVisible() const {
    return std::any_of(order_.begin(), order_.end(), [](const WindowState *w) { return w->widget && w->widget->visible(); });
}
void UI::openCombo(ComboBox &c) {
    popup_ = &c;
    popupFirst_ = 0;
    popupHover_ = -1;
    const f32 desiredHeight = theme_.rowHeight * static_cast<f32>(c.items_.size());
    const f32 below = std::max(0.0f, screen_.h - (c.bounds().y + c.bounds().h));
    const f32 above = std::max(0.0f, c.bounds().y);
    const bool openUp = desiredHeight > below && above > below;
    const f32 available = openUp ? above : below;
    const f32 height = std::min(desiredHeight, available);
    const f32 y = openUp ? c.bounds().y - height : c.bounds().y + c.bounds().h;
    const f32 x = std::clamp(c.bounds().x, 0.0f, std::max(0.0f, screen_.w - c.bounds().w));
    popupRect_ = {x, y, std::min(c.bounds().w, screen_.w), height};
    popupDirty_ = true;
}
void UI::closePopup() {
    if (popup_) {
        popup_ = nullptr;
        popupHover_ = -1;
        popupDirty_ = true;
    }
}

void UI::windowHidden(Window &window) {
    auto belongs = [&window](Component *component) { return component && containingWindow(component) == &window; };
    if (belongs(hover_)) {
        hover_->onMouseExit();
        hover_ = nullptr;
    }
    if (belongs(capture_))
        capture_ = nullptr;
    if (belongs(focus_))
        setFocus(nullptr);
    if (belongs(popup_))
        closePopup();
    if (Entry *e = entry(window.handle_); e && e->state.visible()) { // hidden through the widget (close())
        e->state.flags = e->state.flags & ~WindowFlags::Visible;
        ++stackingRevision_;
        notify(window.handle_, WindowEvent::Hidden);
    }
}

void UI::buildWindow(const WindowState &s, std::vector<Vertex> &out, Rect clip) {
    if (s.widget) {
        {
            PHX_PROFILE_SCOPE("UI::Layout");
            s.widget->doLayout();
        }
        PHX_PROFILE_SCOPE("UI::GeometryBuild");
        Painter painter(out, theme_, clip);
        s.widget->paintTree(painter);
    } else if (s.paint) {
        PHX_PROFILE_SCOPE("UI::GeometryBuild");
        s.paint(out, s.bounds);
    }
}
void UI::buildPopup(std::vector<Vertex> &out) {
    popupDirty_ = false;
    if (!popup_)
        return;
    Painter painter(out, theme_, {0, 0, screen_.w, screen_.h});
    painter.fillRoundedRect(popupRect_, theme_.cornerRadius, theme_.window);
    painter.strokeRoundedRect(popupRect_, theme_.cornerRadius, 1.0f, theme_.border);
    const int rows = static_cast<int>(popupRect_.h / theme_.rowHeight);
    for (int row = 0; row < rows; ++row) {
        const int index = popupFirst_ + row;
        if (index >= static_cast<int>(popup_->items_.size()))
            break;
        Rect r{popupRect_.x + 1, popupRect_.y + row * theme_.rowHeight, popupRect_.w - 2, theme_.rowHeight};
        if (index == popup_->selected_ || index == popupHover_)
            painter.fillRect(r, theme_.selection);
        painter.drawText(r.x + theme_.padding, r.y + (r.h - painter.lineHeight()) / 2, popup_->items_[static_cast<std::size_t>(index)],
                         popup_->itemEnabled(index) ? theme_.text : theme_.disabledText);
    }
}

// ---------------------------------------------------------------- the API on UI::current()
#define PHX_UI_CURRENT(call)                                                                                           \
    UI *ui = UI::current();                                                                                            \
    return ui ? ui->call : PHX_E_NOT_FOUND
HWindow createWindow(const WindowDesc &d, PhxResult *r) {
    if (UI *ui = UI::current())
        return ui->createWindow(d, r);
    if (r)
        *r = PHX_E_NOT_FOUND;
    return {};
}
PhxResult destroyWindow(HWindow h) { PHX_UI_CURRENT(destroyWindow(h)); }
PhxResult showWindow(HWindow h) { PHX_UI_CURRENT(showWindow(h)); }
PhxResult hideWindow(HWindow h) { PHX_UI_CURRENT(hideWindow(h)); }
PhxResult moveWindow(HWindow h, f32 x, f32 y) { PHX_UI_CURRENT(moveWindow(h, x, y)); }
PhxResult resizeWindow(HWindow h, f32 w, f32 hh) { PHX_UI_CURRENT(resizeWindow(h, w, hh)); }
PhxResult setWindowTitle(HWindow h, std::string t) { PHX_UI_CURRENT(setWindowTitle(h, std::move(t))); }
PhxResult setWindowOpacity(HWindow h, f32 o) { PHX_UI_CURRENT(setWindowOpacity(h, o)); }
PhxResult setWindowFocus(HWindow h) { PHX_UI_CURRENT(setWindowFocus(h)); }
PhxResult invalidateWindow(HWindow h, InvalidationFlags w) { PHX_UI_CURRENT(invalidateWindow(h, w)); }
#undef PHX_UI_CURRENT
} // namespace phx::ui
