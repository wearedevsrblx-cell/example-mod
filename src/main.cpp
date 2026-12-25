#include <Geode/Geode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <fstream>

using namespace geode::prelude;

enum class Mode { Off, Record, Play };

struct State { float x, y; double vy; };
struct Input {
    uint32_t step;
    uint8_t button, down, p1;
    State a, b;
};

static Mode g_mode = Mode::Off;
static std::vector<Input> g_macro;
static size_t g_next = 0;
static uint64_t g_seed = 1;
static bool g_injecting = false;
static bool g_resetting = false;

static std::string macroPath(GJGameLevel* level) {
    auto name = level->m_levelID.value() > 0
        ? std::to_string(level->m_levelID.value())
        : "local_" + std::string(level->m_levelName);
    return (Mod::get()->getSaveDir() / (name + ".mac")).string();
}

static void saveMacro(GJGameLevel* level) {
    if (g_macro.empty()) return;
    std::ofstream out(macroPath(level), std::ios::binary);
    out.write(reinterpret_cast<char const*>(&g_seed), sizeof(g_seed));
    out.write(reinterpret_cast<char const*>(g_macro.data()), g_macro.size() * sizeof(Input));
}

static bool loadMacro(GJGameLevel* level) {
    std::ifstream in(macroPath(level), std::ios::binary);
    if (!in.read(reinterpret_cast<char*>(&g_seed), sizeof(g_seed))) return false;
    g_macro.clear();
    Input i;
    while (in.read(reinterpret_cast<char*>(&i), sizeof(i))) g_macro.push_back(i);
    return !g_macro.empty();
}

static State grab(PlayerObject* p) {
    if (!p) return {};
    return { p->m_position.x, p->m_position.y, p->m_yVelocity };
}

static void apply(PlayerObject* p, State const& s) {
    if (!p) return;
    CCPoint pos(s.x, s.y);
    p->m_position = pos;
    p->setPosition(pos);
    p->m_yVelocity = s.vy;
}

static void showDot(GJBaseGameLayer* layer, bool p1) {
    auto player = p1 ? layer->m_player1 : layer->m_player2;
    if (!player || !layer->m_objectLayer) return;
    auto dot = CCSprite::create("smallDot.png");
    if (!dot) return;
    dot->setPosition(player->getPosition());
    dot->setOpacity(110);
    dot->setScale(1.2f);
    dot->runAction(CCSequence::create(
        CCDelayTime::create(0.25f),
        CCFadeOut::create(0.35f),
        CCRemoveSelf::create(),
        nullptr
    ));
    layer->m_objectLayer->addChild(dot, 9999);
}

class $modify(MacroGame, GJBaseGameLayer) {
    bool active() {
        return static_cast<GJBaseGameLayer*>(PlayLayer::get()) == this;
    }

    void handleButton(bool down, int button, bool isPlayer1) {
        if (!active() || g_resetting) {
            return GJBaseGameLayer::handleButton(down, button, isPlayer1);
        }
        // ignore your own taps during playback
        if (g_mode == Mode::Play && !g_injecting) return;

        if (g_mode == Mode::Record) {
            g_macro.push_back({
                m_gameState.m_currentProgress,
                static_cast<uint8_t>(button), down, isPlayer1,
                grab(m_player1), grab(m_player2)
            });
        }
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
        if (down) showDot(this, isPlayer1);
    }

    // same point in the physics step where live inputs are applied
    void processQueuedButtons(float dt, bool clearInputQueue) {
        if (active() && g_mode == Mode::Play) {
            auto now = m_gameState.m_currentProgress;
            while (g_next < g_macro.size() && g_macro[g_next].step <= now) {
                auto const in = g_macro[g_next++];
                apply(m_player1, in.a);
                apply(m_player2, in.b);
                g_injecting = true;
                this->handleButton(in.down, in.button, in.p1);
                g_injecting = false;
            }
        }
        GJBaseGameLayer::processQueuedButtons(dt, clearInputQueue);
    }
};

class $modify(MacroPlay, PlayLayer) {
    void resetLevel() {
        g_resetting = true;
        PlayLayer::resetLevel();
        g_resetting = false;
        if (g_mode == Mode::Off) return;

        // sub-step input options cause desync
        m_clickBetweenSteps = false;
        m_clickOnSteps = false;

        // 0 on a fresh attempt, the saved step after a practice checkpoint
        auto now = m_gameState.m_currentProgress;
        if (now == 0) m_randomSeed = g_seed;

        auto it = std::lower_bound(g_macro.begin(), g_macro.end(), now,
            [](Input const& i, uint32_t s) { return i.step < s; });
        g_next = it - g_macro.begin();

        if (g_mode != Mode::Record) return;
        g_macro.erase(it, g_macro.end());

        // release anything still held at the checkpoint
        std::map<std::pair<int, int>, bool> held;
        for (auto const& i : g_macro) held[{ i.button, i.p1 }] = i.down;
        for (auto const& [key, down] : held) {
            if (!down) continue;
            // the hook records this release
            this->handleButton(false, key.first, key.second);
        }
    }

    void levelComplete() {
        if (g_mode == Mode::Record) saveMacro(m_level);
        g_mode = Mode::Off;
        PlayLayer::levelComplete();
    }

    void onQuit() {
        g_mode = Mode::Off;
        g_macro.clear();
        PlayLayer::onQuit();
    }
};

class $modify(MacroPause, PauseLayer) {
    void addButton(CCMenu* menu, char const* text, std::function<void()> action) {
        auto sprite = ButtonSprite::create(text);
        sprite->setScale(0.55f);
        menu->addChild(CCMenuItemExt::createSpriteExtra(
            sprite, [action](auto) { action(); }
        ));
    }

    void start(Mode mode) {
        auto pl = PlayLayer::get();
        if (!pl) return;
        if (mode == Mode::Record) {
            g_macro.clear();
            g_seed = static_cast<uint64_t>(std::time(nullptr));
        } else if (!loadMacro(pl->m_level)) {
            Notification::create("No macro saved")->show();
            return;
        }
        g_mode = mode;
        this->onResume(nullptr);
        pl->resetLevelFromStart();
    }

    void customSetup() {
        PauseLayer::customSetup();
        auto menu = CCMenu::create();
        auto self = static_cast<MacroPause*>(this);

        self->addButton(menu, "Rec", [self] { self->start(Mode::Record); });
        self->addButton(menu, "Play", [self] { self->start(Mode::Play); });
        self->addButton(menu, "Stop", [] {
            auto pl = PlayLayer::get();
            if (pl && g_mode == Mode::Record) saveMacro(pl->m_level);
            g_mode = Mode::Off;
            Notification::create("Macro stopped")->show();
        });

        menu->setLayout(RowLayout::create()->setGap(8.f)->setAutoScale(false));
        menu->setContentSize({ 220.f, 30.f });
        menu->setPosition({ CCDirector::get()->getWinSize().width / 2, 22.f });
        this->addChild(menu, 100);
    }
};
