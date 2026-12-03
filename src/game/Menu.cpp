#include "game/Menu.hpp"

#include "game/Catalogue.hpp"
#include "sim/Traffic.hpp"
#include "util/Text.hpp"

#include "phx/core/Log.hpp"
#include "phx/gpu/Resources.hpp"
#include "phx/gpu/Textures.hpp"
#include "phx/gpu/VulkanContext.hpp"
#include "phx/jobs/JobSystem.hpp"
#include "phx/platform/UIInput.hpp"
#include "phx/platform/Window.hpp"
#include "phx/render/UIPresenter.hpp"
#include "phx/ui/Font.hpp"
#include "phx/ui/UI.hpp"

#include <GLFW/glfw3.h>

#include <algorithm>
#include <format>
#include <map>

namespace ots {

using namespace phx;
namespace fs = std::filesystem;

namespace {

// One selectable row: a title and a dimmer second line.
class ListItem final : public ui::Component {
public:
    ListItem(std::string title, std::string subtitle, std::function<void()> onSelect)
        : title_(std::move(title)), subtitle_(std::move(subtitle)), onSelect_(std::move(onSelect)) {}
    void setSelected(bool s) {
        if (s != selected_) selected_ = s, repaint();
    }
    ui::Size preferredSize() override {
        const ui::Theme t;
        return {200, ui::fontPixels(t) * 3.2f};
    }
    void onMouseEnter() override { hover_ = true, repaint(); }
    void onMouseExit() override { hover_ = false, repaint(); }
    void onMouseRelease(ui::MouseButton b, f32, f32) override {
        if (b == ui::MouseButton::Left && onSelect_) onSelect_();
    }

protected:
    void paint(ui::Painter& p) override {
        const ui::Theme& t = p.theme();
        const ui::Rect b{bounds().x + 2, bounds().y + 2, bounds().w - 4, bounds().h - 4};
        if (selected_) p.fillRoundedRect(b, t.cornerRadius, t.selection);
        else if (hover_) p.fillRoundedRect(b, t.cornerRadius, t.controlHover);
        if (selected_) p.fillRect({b.x, b.y + 4, 3, b.h - 8}, t.accent);
        p.pushClip(b);
        const f32 lh = p.lineHeight(), x = b.x + t.padding + 4;
        const f32 y = b.y + (b.h - lh * (subtitle_.empty() ? 1 : 2)) / 2;
        p.drawText(x, y, title_, t.text);
        if (!subtitle_.empty()) p.drawText(x, y + lh, subtitle_, t.disabledText);
        p.popClip();
    }

private:
    std::string title_, subtitle_;
    std::function<void()> onSelect_;
    bool selected_ = false, hover_ = false;
};

// Text wrapped to the component's width (UTF-8 aware: breaks at spaces, else at characters).
class Paragraph final : public ui::Component {
public:
    explicit Paragraph(u32 lines, bool dim = false) : lines_(lines), dim_(dim) {}
    void setText(std::string s) {
        if (s != text_) text_ = std::move(s), repaint();
    }
    ui::Size preferredSize() override {
        const ui::Theme t;
        return {300, ui::fontPixels(t) * 1.3f * f32(lines_)};
    }

protected:
    void paint(ui::Painter& p) override {
        const ui::Rect b = bounds();
        p.pushClip(b);
        f32 y = b.y;
        std::string line, word;
        auto flush = [&] {
            p.drawText(b.x, y, line, dim_ ? p.theme().disabledText : p.theme().text);
            y += p.lineHeight();
            line.clear();
        };
        auto push = [&](const std::string& w) {
            if (!line.empty() && p.textWidth(line + w) > b.w) {
                flush();
                if (w == " ") return;
            }
            line += w;
        };
        for (std::size_t i = 0; i < text_.size();) {
            const unsigned char c = static_cast<unsigned char>(text_[i]);
            const std::size_t n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
            const std::string ch = text_.substr(i, n);
            i += n;
            if (ch == "\n") {
                push(word), word.clear(), flush();
                continue;
            }
            if (ch == " ") {
                push(word), word.clear(), push(" ");
                continue;
            }
            word += ch;
            if (p.textWidth(word) > b.w) push(word), word.clear(); // one long word: break anywhere
        }
        push(word);
        if (!line.empty()) flush();
        p.popClip();
    }

private:
    std::string text_;
    u32 lines_;
    bool dim_;
};

// A picture, letterboxed into the component.
class Picture final : public ui::Component {
public:
    void set(u32 slot, f32 aspect) {
        if (slot != slot_ || aspect != aspect_) slot_ = slot, aspect_ = aspect, repaint();
    }
    ui::Size preferredSize() override { return {320, 200}; }

protected:
    void paint(ui::Painter& p) override {
        const ui::Rect b = bounds();
        p.fillRoundedRect(b, p.theme().cornerRadius, p.theme().panel);
        if (!slot_ || aspect_ <= 0) {
            const char* none = "이미지 없음";
            p.drawText(b.x + (b.w - p.textWidth(none)) / 2, b.y + (b.h - p.lineHeight()) / 2, none, p.theme().disabledText);
            return;
        }
        f32 w = b.w, h = w / aspect_;
        if (h > b.h) h = b.h, w = h * aspect_;
        p.drawImage({b.x + (b.w - w) / 2, b.y + (b.h - h) / 2, w, h}, slot_);
    }

private:
    u32 slot_ = 0;
    f32 aspect_ = 0;
};

ui::Container& column(ui::Container& parent, ui::BorderRegion where, const std::string& heading, ui::Label** headingOut = nullptr) {
    auto& c = parent.add(std::make_unique<ui::Container>(), ui::Constraint{where});
    c.setLayout(std::make_unique<ui::BorderLayout>(0, 6));
    auto& h = c.add(std::make_unique<ui::Label>(heading), ui::Constraint{ui::BorderRegion::North});
    if (headingOut) *headingOut = &h;
    return c;
}

std::string clockText(double s) {
    const int t = int(s);
    return std::format("{:02}:{:02}", t / 3600 % 24, t / 60 % 60);
}

} // namespace

bool runMenu(LaunchOptions& opt, Config& cfg) {
    setDefaultCodepage(cfg.get("content", "codepage", "CP949"));
    const Catalogue cat = scanContent(dataRoots(cfg));
    log::info("Menu: {} routes, {} trains in {}", cat.routes.size(), cat.trains.size(), cat.roots.empty() ? "(no data folder)" : cat.roots.front().string());

    const u32 width = u32(cfg.getInt("display", "width", 1600)), height = u32(cfg.getInt("display", "height", 900));
    Window window(width, height, "openTrainSim");
    if (opt.fullscreen || cfg.getBool("display", "fullscreen", false)) window.setFullscreen(true);
    else if (opt.maximized || cfg.getBool("display", "maximized", false)) window.maximize();
    VulkanContext ctx(window, false);
    Bindless bindless(ctx);

    // pictures: route images and train.png, decoded in parallel
    std::map<fs::path, std::pair<u32, f32>> pictures; // file → slot, aspect
    std::vector<Image> images;
    {
        std::vector<fs::path> files;
        for (const RouteEntry& r : cat.routes)
            if (!r.image.empty()) files.push_back(r.image);
        for (const TrainEntry& t : cat.trains)
            if (!t.image.empty()) files.push_back(t.image);
        std::ranges::sort(files);
        files.erase(std::unique(files.begin(), files.end()), files.end());
        images.resize(files.size());
        std::vector<TextureRequest> req;
        for (std::size_t i = 0; i < files.size(); ++i) req.push_back({files[i].string(), true, &images[i]});
        if (!req.empty()) {
            jobs::JobSystem js(jobs::JobSystem::Config{});
            loadTextures(ctx, js, req);
        }
        for (std::size_t i = 0; i < files.size(); ++i) {
            if (!images[i].view || images[i].extent.width <= 4) continue; // missing: grey placeholder
            const u32 slot = bindless.allocateSampled();
            bindless.setMaterialClamped(slot, images[i].view);
            pictures[files[i]] = {slot, f32(images[i].extent.width) / f32(std::max(1u, images[i].extent.height))};
        }
    }
    auto picture = [&](const fs::path& f) { const auto it = pictures.find(f); return it == pictures.end() ? std::pair<u32, f32>{0, 0} : it->second; };

    // ------------------------------------------------------------------ layout
    ui::Theme theme;
    theme.textScale = float(cfg.getNumber("display", "uiScale", 2.0));
    if (!ui::fonts().available()) {
        if (const std::string font = cfg.get("display", "font", ""); !font.empty()) ui::fonts().addFace(font);
        ui::fonts().addSystemFaces();
    }
    ui::UI gui(theme);
    ui::Window& win = gui.addWindow("openTrainSim");
    win.setClosable(false);
    win.content().setLayout(std::make_unique<ui::BorderLayout>(0, 10));
    win.content().setInsets({8, 8, 8, 8});
    auto& root = win.content().add(std::make_unique<ui::Container>(), ui::Constraint{ui::BorderRegion::Center});
    root.setLayout(std::make_unique<ui::BorderLayout>(14, 0));

    int routeSel = -1, trainSel = -1; // trainSel -1: the route's Train.Folder
    bool start = false;
    std::vector<ListItem*> routeItems, trainItems;

    // left: routes
    ui::Container& left = column(root, ui::BorderRegion::West, std::format("노선  ({})", cat.routes.size()));
    auto& routeScroll = left.add(std::make_unique<ui::ScrollPane>(), ui::Constraint{ui::BorderRegion::Center});
    routeScroll.view().setLayout(std::make_unique<ui::BoxLayout>(ui::Axis::Y, 2));
    // right: trains
    ui::Container& right = column(root, ui::BorderRegion::East, std::format("열차  ({})", cat.trains.size()));
    auto& trainScroll = right.add(std::make_unique<ui::ScrollPane>(), ui::Constraint{ui::BorderRegion::Center});
    trainScroll.view().setLayout(std::make_unique<ui::BoxLayout>(ui::Axis::Y, 2));
    // centre: details
    auto& centre = root.add(std::make_unique<ui::Container>(), ui::Constraint{ui::BorderRegion::Center});
    centre.setLayout(std::make_unique<ui::BoxLayout>(ui::Axis::Y, 8));
    auto& routeTitle = centre.add<ui::Label>("노선을 고르세요");
    auto& routePic = centre.add<Picture>();
    auto& routeText = centre.add<Paragraph>(4);
    auto& routePath = centre.add<Paragraph>(2, true);
    centre.add<ui::Separator>();
    auto& trainTitle = centre.add<ui::Label>("");
    auto& trainPic = centre.add<Picture>();
    auto& trainText = centre.add<Paragraph>(2);

    // bottom: options and buttons
    auto& bar = win.content().add(std::make_unique<ui::Container>(), ui::Constraint{ui::BorderRegion::South});
    bar.setLayout(std::make_unique<ui::BorderLayout>(10, 0));
    auto& bottom = bar.add(std::make_unique<ui::Container>(), ui::Constraint{ui::BorderRegion::Center});
    bottom.setLayout(std::make_unique<ui::FlowLayout>(ui::Alignment::Left, 10, 6));
    auto& buttons = bar.add(std::make_unique<ui::Container>(), ui::Constraint{ui::BorderRegion::East});
    buttons.setLayout(std::make_unique<ui::FlowLayout>(ui::Alignment::Right, 10, 6));
    bottom.add<ui::Label>("출발 시각");
    auto& timeField = bottom.add<ui::TextField>(opt.startTime ? clockText(*opt.startTime) : cfg.get("menu", "time"), 6);
    bottom.add<ui::Label>("서버");
    auto& serverField = bottom.add<ui::TextField>(opt.connect.empty() ? cfg.get("menu", "server") : opt.connect, 16);
    bottom.add<ui::Label>("이름");
    auto& nameField = bottom.add<ui::TextField>(cfg.get("menu", "name", opt.playerName), 8);
    auto& dispatcherBox = bottom.add<ui::CheckBox>("관제사로 접속", opt.dispatcher);
    auto& autopilotBox = bottom.add<ui::CheckBox>("자동 운전", opt.autopilot);
    auto& status = buttons.add<ui::Label>("");
    auto& quitButton = buttons.add<ui::Button>("  종료  ");
    auto& startButton = buttons.add<ui::Button>("   운행 시작 (Enter)   ");

    auto showTrain = [&] {
        for (std::size_t i = 0; i < trainItems.size(); ++i) trainItems[i]->setSelected(int(i) == trainSel + 1);
        const TrainEntry* t = trainSel >= 0 ? &cat.trains[std::size_t(trainSel)] : nullptr;
        if (!t && routeSel >= 0) { // the route's own train, when it is installed
            const std::string& hint = cat.routes[std::size_t(routeSel)].trainHint;
            for (const TrainEntry& e : cat.trains)
                if (!hint.empty() && iequals(e.name, hint)) t = &e;
        }
        trainTitle.setText(t ? "열차: " + t->name + (trainSel < 0 ? "  (노선 기본)" : "") : "열차: 노선 기본값");
        trainText.setText(t ? t->description : "");
        const auto [slot, aspect] = t ? picture(t->image) : std::pair<u32, f32>{0, 0};
        trainPic.set(slot, aspect);
    };
    auto showRoute = [&] {
        for (std::size_t i = 0; i < routeItems.size(); ++i) routeItems[i]->setSelected(int(i) == routeSel);
        startButton.setEnabled(routeSel >= 0);
        if (routeSel < 0) return;
        const RouteEntry& r = cat.routes[std::size_t(routeSel)];
        routeTitle.setText("노선: " + r.name + (r.world ? "  (컴파일된 세계)" : r.native ? "  (openTrainSim 형식)" : ""));
        routeText.setText(r.comment.empty() ? "설명 없음" : r.comment);
        std::error_code ec;
        const fs::path rel = cat.roots.empty() ? r.file : fs::relative(r.file, cat.roots.front(), ec);
        routePath.setText(rel.string() + (r.trainHint.empty() ? "" : "   ·   기본 열차 " + r.trainHint));
        const auto [slot, aspect] = picture(r.image);
        routePic.set(slot, aspect);
        showTrain();
    };

    for (std::size_t i = 0; i < cat.routes.size(); ++i) {
        const RouteEntry& r = cat.routes[i];
        std::string sub = r.comment;
        if (sub.size() > 60) { // first ~60 bytes, on a character boundary
            std::size_t n = 60;
            while (n > 0 && (static_cast<unsigned char>(sub[n]) & 0xC0) == 0x80) --n;
            sub = sub.substr(0, n) + "…";
        }
        routeItems.push_back(&routeScroll.view().add<ListItem>(r.name, sub, [&, i] { routeSel = int(i), showRoute(); }));
    }
    trainItems.push_back(&trainScroll.view().add<ListItem>("노선 기본 열차", "Train.Folder", [&] { trainSel = -1, showTrain(); }));
    for (std::size_t i = 0; i < cat.trains.size(); ++i) {
        const TrainEntry& t = cat.trains[i];
        trainItems.push_back(&trainScroll.view().add<ListItem>(t.name, t.description, [&, i] { trainSel = int(i), showTrain(); }));
    }
    if (cat.routes.empty())
        routeText.setText("data/Railway/Route 에서 노선을 찾지 못했습니다. openTrainSim.cfg 의 [content] dataDir 로 데이터 폴더를 지정할 수 있습니다.");

    // remembered choice
    const fs::path lastRoute = opt.route.empty() ? fs::path(cfg.get("menu", "route", cfg.get("content", "route"))) : opt.route;
    const fs::path lastTrain = opt.train.empty() ? fs::path(cfg.get("menu", "train")) : opt.train;
    for (std::size_t i = 0; i < cat.routes.size(); ++i)
        if (std::error_code ec; !lastRoute.empty() && fs::equivalent(cat.routes[i].file, lastRoute, ec)) routeSel = int(i);
    for (std::size_t i = 0; i < cat.trains.size(); ++i)
        if (std::error_code ec; !lastTrain.empty() && fs::equivalent(cat.trains[i].folder, lastTrain, ec)) trainSel = int(i);
    if (routeSel < 0 && !cat.routes.empty()) routeSel = 0;
    showRoute();
    showTrain();

    auto begin = [&] {
        if (const std::string t = std::string(trim(timeField.text())); !t.empty() && !parseClock(t)) {
            status.setText("출발 시각은 HH:MM 형식");
            return;
        }
        if (routeSel < 0) return;
        start = true;
        window.requestClose();
    };
    startButton.addActionListener(begin);
    quitButton.addActionListener([&] { window.requestClose(); });

    // ------------------------------------------------------------------ frame loop
    std::vector<ui::Vertex> uiVerts, frameVerts;
    {
        UIPresenter presenter(ctx, bindless, window, cfg.getBool("display", "vsync", true) ? PresentPolicy::Vsync : PresentPolicy::LowLatency);
        constexpr float kClear[4] = {0.02f, 0.03f, 0.05f, 1.0f};
        Extent2D laidOut{};
        for (long frame = 0; !window.shouldClose(); ++frame) {
            window.pollEvents();
            for (const InputEvent& e : window.drainInput().events) {
                if (e.type == InputEvent::Type::Key && e.down && (e.code == GLFW_KEY_ENTER || e.code == GLFW_KEY_KP_ENTER) && !start) begin();
                if (e.type == InputEvent::Type::Key && e.down && e.code == GLFW_KEY_ESCAPE) window.requestClose();
                if (opt.maxFrames <= 0) feedUi(gui, e);
            }
            if (opt.maxFrames > 0 && frame >= opt.maxFrames) {
                start = routeSel >= 0;
                break;
            }
            const Extent2D fb = window.framebufferSize();
            if (fb.empty()) {
                window.waitEvents(0.1);
                continue;
            }
            gui.setScreenSize(f32(fb.width), f32(fb.height));
            if (fb != laidOut) { // the menu fills the window; side lists a quarter of it each
                laidOut = fb;
                const f32 m = 24;
                win.setBounds({m, m, f32(fb.width) - 2 * m, f32(fb.height) - 2 * m});
                left.setPreferredSize({f32(fb.width) * 0.27f, 0});
                right.setPreferredSize({f32(fb.width) * 0.24f, 0});
                routePic.setPreferredSize({0, f32(fb.height) * 0.26f});
                trainPic.setPreferredSize({0, f32(fb.height) * 0.16f});
                win.revalidate();
            }
            const bool changed = gui.build(uiVerts);
            if (changed) { // backdrop: a dark vertical gradient behind the menu window
                frameVerts.clear();
                ui::Painter bg(frameVerts, theme, {0, 0, f32(fb.width), f32(fb.height)});
                bg.fillRectGradient({0, 0, f32(fb.width), f32(fb.height)}, ui::rgba(18, 24, 36), ui::rgba(6, 8, 12));
                frameVerts.insert(frameVerts.end(), uiVerts.begin(), uiVerts.end());
            }
            presenter.present(frameVerts, changed, kClear);
        }
    } // presenter: waits for the GPU before the pictures go
    for (Image& i : images) destroyImage(ctx, i);
    if (!start) return false;

    // ------------------------------------------------------------------ result
    opt.route = routeSel >= 0 ? cat.routes[std::size_t(routeSel)].file : fs::path();
    opt.train = trainSel >= 0 ? cat.trains[std::size_t(trainSel)].folder : fs::path();
    opt.startTime = parseClock(std::string(trim(timeField.text())));
    opt.connect = std::string(trim(serverField.text()));
    if (const std::string n = std::string(trim(nameField.text())); !n.empty()) opt.playerName = n;
    opt.dispatcher = dispatcherBox.selected();
    opt.autopilot = autopilotBox.selected();
    cfg.set("menu", "route", opt.route.string());
    cfg.set("menu", "train", opt.train.string());
    cfg.set("menu", "time", std::string(trim(timeField.text())));
    cfg.set("menu", "server", opt.connect);
    cfg.set("menu", "name", opt.playerName);
    if (!cfg.save(opt.configFile)) log::warn("Cannot save {}", opt.configFile.string());
    log::info("Menu: {} / {}", opt.route.string(), opt.train.empty() ? "(route default)" : opt.train.string());
    return true;
}

} // namespace ots
