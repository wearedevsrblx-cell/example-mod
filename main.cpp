#include <Geode/Geode.hpp>
#include <Geode/modify/EditorUI.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/utils/cocos.hpp>
#include <random>

using namespace geode::prelude;

constexpr int DECO_GROUP = 9999;   // marks generated deco
constexpr int HIDDEN_GROUP = 9998; // marks layout we hid

// ---------- State ----------
struct Palette { std::string name, why; std::array<ccColor3B, 4> c; int score; };
struct ColorState { int id; ccColor3B color; bool blend; };
struct Step {
    Ref<UndoObject> undo;
    std::vector<Ref<GameObject>> hidden;
    std::vector<ColorState> colors;
};
static std::array<int, 4> g_ch{};   // base, detail, glow, hazard
static std::array<bool, 4> g_lock{};
static std::array<ccColor3B, 4> g_locked{};
static std::vector<Step> g_steps;
static std::vector<ColorState> g_lastColors;
static int g_seed = 0;
static bool g_topOnly = false, g_depth = true, g_slopes = true;

static void toast(std::string const& s) { Notification::create(s)->show(); }

// ---------- Color math ----------
struct HSL { float h, s, l; };
static HSL toHSL(ccColor3B c) {
    float r = c.r / 255.f, g = c.g / 255.f, b = c.b / 255.f;
    float mx = std::max({r, g, b}), mn = std::min({r, g, b}), d = mx - mn;
    float l = (mx + mn) / 2, h = 0, s = 0;
    if (d > 0) {
        s = d / (1 - std::abs(2 * l - 1));
        if (mx == r) h = std::fmod((g - b) / d, 6.f);
        else if (mx == g) h = (b - r) / d + 2;
        else h = (r - g) / d + 4;
        h *= 60;
        if (h < 0) h += 360;
    }
    return {h, s, l};
}
static ccColor3B toRGB(float h, float s, float l) {
    h = std::fmod(h + 720.f, 360.f);
    s = std::clamp(s, 0.f, 1.f);
    l = std::clamp(l, 0.f, 1.f);
    float c = (1 - std::abs(2 * l - 1)) * s;
    float x = c * (1 - std::abs(std::fmod(h / 60, 2.f) - 1)), m = l - c / 2;
    float r = 0, g = 0, b = 0;
    if (h < 60) { r = c; g = x; } else if (h < 120) { r = x; g = c; }
    else if (h < 180) { g = c; b = x; } else if (h < 240) { g = x; b = c; }
    else if (h < 300) { r = x; b = c; } else { r = c; b = x; }
    return ccc3((r + m) * 255, (g + m) * 255, (b + m) * 255);
}
static float lum(ccColor3B c) {
    auto f = [](float v) {
        v /= 255;
        return v <= .04045f ? v / 12.92f : std::pow((v + .055f) / 1.055f, 2.4f);
    };
    return .2126f * f(c.r) + .7152f * f(c.g) + .0722f * f(c.b);
}
static int contrast(ccColor3B a, ccColor3B b) {
    float x = lum(a), y = lum(b);
    float ratio = (std::max(x, y) + .05f) / (std::min(x, y) + .05f);
    return std::clamp(int((ratio - 1) / 6 * 100), 0, 100);
}

// ---------- Level helpers ----------
static std::map<int, std::string> props(GameObject* o, LevelEditorLayer* lel) {
    std::string s = o->getSaveString(lel);
    std::map<int, std::string> out;
    std::stringstream ss(s);
    std::string k, v;
    while (std::getline(ss, k, ',') && std::getline(ss, v, ','))
        if (auto n = numFromString<int>(k)) out[n.unwrap()] = v;
    return out;
}
static std::vector<GameObject*> toVec(CCArray* a) {
    std::vector<GameObject*> v;
    if (a) for (auto o : CCArrayExt<GameObject*>(a)) v.push_back(o);
    return v;
}
static std::vector<GameObject*> selection(EditorUI* ui) {
    auto v = toVec(ui->getSelectedObjects());
    if (v.empty() && ui->m_selectedObject) v.push_back(ui->m_selectedObject);
    return v;
}
static bool hasGroup(GameObject* o, int id) {
    if (o->m_groups)
        for (int i = 0; i < o->m_groupCount; i++)
            if (o->m_groups->at(i) == id) return true;
    return false;
}
static ColorState readColor(LevelEditorLayer* l, int id) {
    auto a = l->m_effectManager->getColorAction(id);
    return {id, a->m_fromColor, a->m_blending};
}
static void writeColor(LevelEditorLayer* l, ColorState s) {
    auto a = l->m_effectManager->getColorAction(s.id);
    a->m_color = a->m_fromColor = a->m_toColor = s.color;
    a->m_blending = s.blend;
}

// every channel referenced by objects, triggers, or copy colors
static std::set<int> referencedChannels(LevelEditorLayer* l) {
    std::set<int> used;
    for (auto o : toVec(l->m_objects)) {
        auto p = props(o, l);
        for (int key : {21, 22, 23, 50, 51, 260})
            if (p.contains(key))
                if (auto n = numFromString<int>(p[key])) used.insert(n.unwrap());
        if (o->m_baseColor) used.insert(o->m_baseColor->m_colorID);
        if (o->m_detailColor) used.insert(o->m_detailColor->m_colorID);
    }
    for (int i = 1; i <= 999; i++) {
        int copy = l->m_effectManager->getColorAction(i)->m_copyID;
        if (copy) used.insert(copy);
    }
    return used;
}
static bool allocate(LevelEditorLayer* l) {
    auto used = referencedChannels(l);
    int found = 0;
    for (int i = 1; i <= 999 && found < 4; i++) {
        auto a = l->m_effectManager->getColorAction(i);
        auto c = a->m_fromColor;
        bool custom = c.r != 255 || c.g != 255 || c.b != 255 || a->m_blending || a->m_copyID;
        if (!used.contains(i) && !custom) g_ch[found++] = i;
    }
    if (found < 4) g_ch = {};
    return found == 4;
}

// ---------- Thinker ----------
static std::vector<Palette> think(LevelEditorLayer* l) {
    auto bg = readColor(l, 1000).color;
    std::map<int, int> count;
    for (auto o : toVec(l->m_objects))
        if (o->m_baseColor && o->m_baseColor->m_colorID > 0 && o->m_baseColor->m_colorID < 1000)
            count[o->m_baseColor->m_colorID]++;
    float x = 0, y = 0;
    auto add = [&](ccColor3B c, float w) {
        auto h = toHSL(c);
        float rad = h.h * 0.0174533f;
        x += std::cos(rad) * h.s * w;
        y += std::sin(rad) * h.s * w;
    };
    add(bg, 3);
    add(readColor(l, 1001).color, 2);
    add(readColor(l, 1002).color, 1);
    int total = std::max<int>(1, l->m_objects->count());
    for (auto [id, n] : count) add(readColor(l, id).color, 3.f * n / total);

    float hue = std::atan2(y, x) * 57.29578f;
    bool dark = lum(bg) < .18f;
    std::mt19937 rng(g_seed);
    std::uniform_real_distribution<float> j(-14, 14);
    float base = dark ? .55f : .22f;

    auto make = [&](std::string name, std::string why, float h, float s, float bl) {
        h += g_seed ? j(rng) : 0;
        Palette p{name, why, {
            toRGB(h, s, bl), toRGB(h, s * .9f, bl + (dark ? .2f : -.1f)),
            toRGB(h + 15, 1, .6f), toRGB(h + 180, 1, dark ? .6f : .45f)}, 0};
        for (int i = 0; i < 4; i++)
            if (g_lock[i]) p.c[i] = g_locked[i];
        p.score = contrast(p.c[0], bg);
        return p;
    };
    std::vector<Palette> out{
        make("Analogous", "Near the level hue, shifted in light", hue + 25, .65f, base),
        make("Cool Shadow", "Blue-leaning shade adds depth", hue + (220 - hue) * .5f, .55f, base * .85f),
        make("Split Pop", "Near-opposite hue stands out", hue + 150, .8f, base),
        make("Slate", "Muted, keeps hazards easy to see", hue, .12f, base)};
    std::stable_sort(out.begin(), out.end(), [](auto& a, auto& b) { return a.score > b.score; });
    return out;
}
static bool applyPalette(LevelEditorLayer* l, Palette const& p) {
    if (!g_ch[0] && !allocate(l)) { toast("Not enough free channels"); return false; }
    g_lastColors.clear();
    for (int i = 0; i < 4; i++) {
        g_lastColors.push_back(readColor(l, g_ch[i]));
        writeColor(l, {g_ch[i], p.c[i], i == 2});
    }
    return true;
}

// ---------- Detailer ----------
static std::string piece(float x, float y, float sx, float sy, int ch, int z,
                         float rot = 0, bool ldm = false) {
    return fmt::format("1,{},2,{},3,{},128,{},129,{},6,{},21,{},24,3,25,{},57,{},121,1{};",
        Mod::get()->getSettingValue<int64_t>("fill-id"), x, y, sx, sy, rot,
        ch, z, DECO_GROUP, ldm ? ",103,1" : "");
}

static void build(EditorUI* ui) {
    auto l = ui->m_editorLayer;
    auto sel = selection(ui);
    if (sel.empty()) return toast("Select layout blocks first");
    std::vector<ColorState> before;
    if (!g_ch[0]) {
        if (!applyPalette(l, think(l).front())) return;
        before = g_lastColors;
    }

    std::set<std::pair<int, int>> cells;
    for (auto o : toVec(l->m_objects)) {
        if (o->m_objectType != GameObjectType::Solid || hasGroup(o, DECO_GROUP)) continue;
        auto r = o->getObjectRect();
        for (float x = r.getMinX() + 15; x < r.getMaxX(); x += 30)
            for (float y = r.getMinY() + 15; y < r.getMaxY(); y += 30)
                cells.insert({int(std::floor(x / 30)), int(std::floor(y / 30))});
    }

    std::string s;
    std::vector<Ref<GameObject>> originals;
    for (auto o : sel) {
        if (hasGroup(o, DECO_GROUP) || hasGroup(o, HIDDEN_GROUP) || o->m_isHide) continue;
        auto p = o->getPosition();
        auto r = o->getObjectRect();

        if (o->m_objectType == GameObjectType::Slope) {
            if (!g_slopes) continue;
            bool flipped = o->isFlipX() ^ o->isFlipY() ^ (std::abs(int(o->getRotation())) % 180 == 90);
            float ang = std::atan2(r.size.height, r.size.width) * 57.29578f;
            float len = std::hypot(r.size.width, r.size.height) / 30;
            float rot = flipped ? ang : -ang;
            // slopes get outline + glow; there is no triangular fill piece
            s += piece(r.getMidX(), r.getMidY(), len, .07f, g_ch[1], 6, rot);
            s += piece(r.getMidX(), r.getMidY(), len, .18f, g_ch[2], 8, rot, true);
        } else {
            bool square = o->m_objectType == GameObjectType::Solid &&
                std::abs(r.size.width - 30) < 1 && std::abs(r.size.height - 30) < 1;
            if (!square) continue;
            int cx = std::floor(p.x / 30), cy = std::floor(p.y / 30);
            bool top = !cells.contains({cx, cy + 1}), bot = !cells.contains({cx, cy - 1});
            bool lft = !cells.contains({cx - 1, cy}), rgt = !cells.contains({cx + 1, cy});
            bool inner = !(top || bot || lft || rgt);

            s += piece(p.x, p.y, 1, 1, g_ch[0], 2);
            if (!inner) s += piece(p.x, p.y, .5f, .5f, g_ch[0], 4, 0, true);
            else if (g_depth) s += piece(p.x, p.y, .75f, .75f, g_ch[1], 4, 0, true);

            auto edge = [&](int dx, int dy) {
                bool h = dy != 0;
                s += piece(p.x + dx * 14, p.y + dy * 14, h ? 1 : .07f, h ? .07f : 1, g_ch[1], 6);
                if (!g_topOnly || dy == 1)
                    s += piece(p.x + dx * 17, p.y + dy * 17, h ? 1 : .18f, h ? .18f : 1,
                               g_ch[2], 8, 0, true);
            };
            if (top) edge(0, 1);
            if (bot) edge(0, -1);
            if (lft) edge(-1, 0);
            if (rgt) edge(1, 0);
            if (g_depth)
                for (int dx : {-1, 1})
                    for (int dy : {-1, 1})
                        if ((dx < 0 ? lft : rgt) && (dy < 0 ? bot : top))
                            s += piece(p.x + dx * 10, p.y + dy * 10, .12f, .12f, g_ch[1], 7);
        }
        originals.push_back(o);
    }
    if (s.empty()) return toast("No 30x30 solids or slopes selected");

    auto made = l->createObjectsFromString(s, true, false);
    for (auto o : originals) {
        o->m_isHide = true;
        l->addToGroup(o, HIDDEN_GROUP, false);
    }
    auto undo = UndoObject::createWithArray(made, UndoCommand::Paste);
    l->m_undoObjects->addObject(undo);
    g_steps.push_back({undo, originals, before});
    ui->deselectAll();
    ui->selectObjects(made, true);
    ui->updateButtons();
    toast(fmt::format("Added {} deco objects", made->count()));
}

static void removeObjects(EditorUI* ui, std::vector<GameObject*> const& list) {
    if (list.empty()) return;
    auto arr = CCArray::create();
    for (auto o : list) arr->addObject(o);
    ui->m_editorLayer->m_undoObjects->addObject(
        UndoObject::createWithArray(arr, UndoCommand::DeleteMulti));
    ui->deselectAll();
    for (auto o : list) ui->deleteObject(o, true);
    ui->updateButtons();
}

static void unDeco(EditorUI* ui) {
    auto l = ui->m_editorLayer;
    auto sel = selection(ui);
    std::vector<CCPoint> spots;
    for (auto o : sel)
        if (hasGroup(o, HIDDEN_GROUP) || hasGroup(o, DECO_GROUP)) spots.push_back(o->getPosition());
    std::vector<GameObject*> gone;
    for (auto o : toVec(l->m_objects)) {
        bool near = std::any_of(spots.begin(), spots.end(), [&](CCPoint p) {
            return std::abs(p.x - o->getPositionX()) <= 17 && std::abs(p.y - o->getPositionY()) <= 17;
        });
        if (!near) continue;
        if (hasGroup(o, DECO_GROUP)) gone.push_back(o);
        else if (hasGroup(o, HIDDEN_GROUP)) {
            o->m_isHide = false;
            l->removeFromGroup(o, HIDDEN_GROUP);
        }
    }
    removeObjects(ui, gone);
    toast("Layout restored");
}

// ---------- Hazards and pulse ----------
static void tintHazards(EditorUI* ui) {
    if (!g_ch[3]) return toast("Apply a palette first");
    int n = 0;
    for (auto o : selection(ui)) {
        if (o->m_objectType != GameObjectType::Hazard &&
            o->m_objectType != GameObjectType::AnimatedHazard) continue;
        if (o->m_baseColor) o->m_baseColor->m_colorID = g_ch[3];
        n++;
    }
    toast(fmt::format("Tinted {} hazards", n));
}
static void addPulses(EditorUI* ui) {
    auto sel = selection(ui);
    if (!g_ch[0] || sel.empty()) return toast("Apply a palette and select a section");
    float lo = 1e9f, hi = -1e9f;
    for (auto o : sel) {
        lo = std::min(lo, o->getPositionX());
        hi = std::max(hi, o->getPositionX());
    }
    float beat = 60.f / Mod::get()->getSettingValue<int64_t>("bpm");
    float step = beat * 311.58f; // assumes 1x speed
    auto c = readColor(ui->m_editorLayer, g_ch[2]).color;
    std::string s;
    int n = 0;
    for (float x = lo; x <= hi && n < 200; x += step, n++)
        s += fmt::format("1,1006,2,{},3,915,7,{},8,{},9,{},45,0.05,46,0.05,47,{},51,{},52,0;",
                         x, int(c.r), int(c.g), int(c.b), beat * .6f, g_ch[0]);
    auto made = ui->m_editorLayer->createObjectsFromString(s, true, false);
    ui->m_editorLayer->m_undoObjects->addObject(
        UndoObject::createWithArray(made, UndoCommand::Paste));
    toast(fmt::format("Added {} pulse triggers", n));
}

// ---------- Cleanup ----------
static void cleanDupes(EditorUI* ui) {
    auto l = ui->m_editorLayer;
    auto list = selection(ui);
    if (list.empty()) list = toVec(l->m_objects);
    std::set<std::string> seen;
    std::vector<GameObject*> dupes;
    for (auto o : list) {
        std::string key = o->getSaveString(l); // only exact copies match
        if (!seen.insert(key).second) dupes.push_back(o);
    }
    removeObjects(ui, dupes);
    toast(fmt::format("Removed {} duplicates", dupes.size()));
}
static void sweep(EditorUI* ui) {
    auto l = ui->m_editorLayer;
    std::set<int> groups{DECO_GROUP, HIDDEN_GROUP};
    std::set<int> skip{1, 2, 3, 6, 21, 22, 24, 25, 32, 57, 128, 129};
    // deliberately over-counts references, so it errs toward keeping groups
    for (auto o : toVec(l->m_objects))
        for (auto& [k, v] : props(o, l)) {
            if (skip.contains(k)) continue;
            std::stringstream ss(v);
            std::string part;
            while (std::getline(ss, part, '.'))
                if (auto n = numFromString<int>(part)) groups.insert(n.unwrap());
        }
    int stripped = 0;
    for (auto o : toVec(l->m_objects)) {
        std::vector<int> drop;
        if (o->m_groups)
            for (int i = 0; i < o->m_groupCount; i++)
                if (!groups.contains(o->m_groups->at(i))) drop.push_back(o->m_groups->at(i));
        for (int g : drop) l->removeFromGroup(o, g), stripped++;
    }
    auto used = referencedChannels(l);
    int reset = 0;
    for (int i = 1; i <= 999; i++) {
        auto s = readColor(l, i);
        if (used.contains(i) || (s.color.r == 255 && s.color.g == 255 && s.color.b == 255 && !s.blend))
            continue;
        writeColor(l, {i, {255, 255, 255}, false});
        reset++;
    }
    toast(fmt::format("Stripped {} groups, reset {} channels", stripped, reset));
}
static void autoLDM(EditorUI* ui) {
    int n = 0;
    for (auto o : toVec(ui->m_editorLayer->m_objects))
        if (hasGroup(o, DECO_GROUP) && (o->m_zOrder == 4 || o->m_zOrder == 8))
            o->m_isHighDetail = true, n++;
    toast(fmt::format("Flagged {} objects for LDM", n));
}

// ---------- Popup ----------
class DecoPopup : public geode::Popup {
    EditorUI* m_ui = nullptr;
    CCNode* m_body = nullptr;
    CCMenu* m_menu = nullptr;
    int m_tab = 0;

    bool init(EditorUI* ui) {
        if (!Popup::init(420.f, 290.f)) return false;
        m_ui = ui;
        this->setTitle("Smart Deco");
        refresh();
        return true;
    }
    void button(std::string const& text, CCPoint pos, std::function<void()> fn, float scale = .55f) {
        auto spr = ButtonSprite::create(text.c_str());
        spr->setScale(scale);
        auto b = CCMenuItemExt::createSpriteExtra(spr, [fn](auto) { fn(); });
        b->setPosition(pos);
        m_menu->addChild(b);
    }
    void label(std::string const& text, CCPoint pos, float scale = .4f) {
        auto t = CCLabelBMFont::create(text.c_str(), "bigFont.fnt");
        t->setScale(scale);
        t->setAnchorPoint({0, .5f});
        t->setPosition(pos);
        m_body->addChild(t);
    }
    void swatch(ccColor3B c, CCPoint pos, int lockIndex) {
        auto n = CCNode::create();
        n->setContentSize({22, 22});
        n->addChild(CCLayerColor::create(ccc4(c.r, c.g, c.b, 255), 22, 22));
        if (lockIndex >= 0 && g_lock[lockIndex]) {
            auto mark = CCLabelBMFont::create("L", "bigFont.fnt");
            mark->setScale(.4f);
            mark->setPosition({11, 11});
            n->addChild(mark);
        }
        auto b = CCMenuItemExt::createSpriteExtra(n, [this, c, lockIndex](auto) {
            if (lockIndex < 0) return;
            g_lock[lockIndex] = !g_lock[lockIndex];
            g_locked[lockIndex] = c;
            later();
        });
        b->setPosition(pos);
        m_menu->addChild(b);
    }
    void later() {
        queueInMainThread([self = Ref(this)] { self->refresh(); });
    }
    void refresh() {
        if (m_body) m_body->removeFromParent();
        m_body = CCNode::create();
        m_mainLayer->addChild(m_body);
        m_menu = CCMenu::create();
        m_menu->setPosition({0, 0});
        m_body->addChild(m_menu);
        int i = 0;
        for (auto name : {"Colors", "Detail", "Clean"}) {
            button(name, {120.f + i * 90, 245}, [this, i] { m_tab = i; later(); }, i == m_tab ? .7f : .55f);
            i++;
        }
        auto ui = m_ui;
        auto l = ui->m_editorLayer;

        if (m_tab == 0) {
            auto bg = readColor(l, 1000).color;
            label(lum(bg) < .18f ? "Dark level" : "Bright level", {20, 217});
            for (int k = 0; k < 3; k++)
                swatch(readColor(l, 1000 + k).color, {150.f + k * 26, 217}, -1);
            if (g_ch[0])
                label(fmt::format("Ch {},{},{},{}", g_ch[0], g_ch[1], g_ch[2], g_ch[3]), {235, 217}, .3f);
            float y = 185;
            for (auto& p : think(l)) {
                label(fmt::format("{} {}{}", p.name, p.score, p.score < 25 ? " !LOW" : ""), {20, y + 6}, .33f);
                label(p.why, {20, y - 7}, .22f);
                for (int k = 0; k < 4; k++) swatch(p.c[k], {225.f + k * 27, y}, k);
                button("Use", {375, y}, [this, l, p] { applyPalette(l, p); later(); }, .5f);
                y -= 34;
            }
            button("Re-Roll", {70, 30}, [this] { g_seed++; later(); });
            button("Revert", {160, 30}, [this, l] {
                for (auto& c : g_lastColors) writeColor(l, c);
                later();
            });
            button("Tint Spikes", {260, 30}, [ui] { tintHazards(ui); });
            button("Pulse", {360, 30}, [ui] { addPulses(ui); });
        } else if (m_tab == 1) {
            button(g_slopes ? "Slopes: ON" : "Slopes: OFF", {210, 200}, [this] { g_slopes = !g_slopes; later(); });
            button(g_depth ? "Depth + Rivets: ON" : "Depth + Rivets: OFF", {210, 165},
                   [this] { g_depth = !g_depth; later(); });
            button(g_topOnly ? "Glow: Top Only" : "Glow: All Edges", {210, 130},
                   [this] { g_topOnly = !g_topOnly; later(); });
            button("Decorate", {140, 70}, [this, ui] { this->onClose(nullptr); build(ui); }, .8f);
            button("Un-Deco", {285, 70}, [this, ui] { this->onClose(nullptr); unDeco(ui); }, .8f);
        } else {
            button("Remove Duplicates", {210, 190}, [ui] { cleanDupes(ui); }, .7f);
            button("Sweep Unused", {210, 140}, [ui] {
                createQuickPopup("Sweep", "Strip unused groups and reset unused colors? "
                    "This <cr>cannot be undone</c>.", "Cancel", "Sweep",
                    [ui](auto, bool yes) { if (yes) sweep(ui); });
            }, .7f);
            button("Auto-LDM", {210, 90}, [ui] { autoLDM(ui); }, .7f);
        }
    }
public:
    static DecoPopup* create(EditorUI* ui) {
        auto p = new DecoPopup;
        if (p->init(ui)) { p->autorelease(); return p; }
        delete p;
        return nullptr;
    }
};

// ---------- Draggable button ----------
class DragButton : public CCLayer {
    EditorUI* m_ui = nullptr;
    CCNode* m_icon = nullptr;
    CCPoint m_start;
    bool m_dragged = false;
public:
    static DragButton* create(EditorUI* ui) {
        auto b = new DragButton;
        if (!b->CCLayer::init()) { delete b; return nullptr; }
        b->autorelease();
        b->m_ui = ui;
        b->m_icon = ButtonSprite::create("Deco");
        b->m_icon->setScale(.6f);
        b->m_icon->setPosition({
            Mod::get()->getSavedValue<float>("x", 60.f),
            Mod::get()->getSavedValue<float>("y", 180.f)});
        b->addChild(b->m_icon);
        return b;
    }
    void onEnter() override {
        CCLayer::onEnter();
        CCDirector::get()->getTouchDispatcher()->addTargetedDelegate(this, -129, true);
    }
    void onExit() override {
        CCDirector::get()->getTouchDispatcher()->removeDelegate(this);
        CCLayer::onExit();
    }
    bool ccTouchBegan(CCTouch* t, CCEvent*) override {
        if (!this->isVisible()) return false;
        m_start = t->getLocation();
        m_dragged = false;
        return m_icon->boundingBox().containsPoint(this->convertTouchToNodeSpace(t));
    }
    void ccTouchMoved(CCTouch* t, CCEvent*) override {
        if (ccpDistance(m_start, t->getLocation()) > 8) m_dragged = true;
        if (m_dragged) m_icon->setPosition(this->convertTouchToNodeSpace(t));
    }
    void ccTouchEnded(CCTouch*, CCEvent*) override {
        if (!m_dragged) return DecoPopup::create(m_ui)->show();
        Mod::get()->setSavedValue<float>("x", m_icon->getPositionX());
        Mod::get()->setSavedValue<float>("y", m_icon->getPositionY());
    }
};

// ---------- Hooks ----------
class $modify(DecoEditorUI, EditorUI) {
    struct Fields { DragButton* button = nullptr; };

    bool init(LevelEditorLayer* lel) {
        if (!EditorUI::init(lel)) return false;
        g_ch = {};
        g_lock = {};
        g_steps.clear();
        g_lastColors.clear();
        m_fields->button = DragButton::create(this);
        this->addChild(m_fields->button, 100);
        return true;
    }
    void showUI(bool show) {
        EditorUI::showUI(show);
        if (m_fields->button) m_fields->button->setVisible(show);
    }
    // one Undo press also unhides the layout and restores colors
    void undoLastAction(CCObject* sender) {
        auto last = m_editorLayer->m_undoObjects->lastObject();
        if (!g_steps.empty() && last == g_steps.back().undo.data()) {
            for (auto& o : g_steps.back().hidden) {
                o->m_isHide = false;
                m_editorLayer->removeFromGroup(o, HIDDEN_GROUP);
            }
            for (auto& c : g_steps.back().colors) writeColor(m_editorLayer, c);
            if (!g_steps.back().colors.empty()) g_ch = {};
            g_steps.pop_back();
        }
        EditorUI::undoLastAction(sender);
    }
};
