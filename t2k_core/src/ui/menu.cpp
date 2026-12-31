// ============================================================================
// menu.cpp — shared options/menu system. See menu.h.
// Moved from platform_3ds/menu_3ds.cpp; layout, timings and rendering are that
// code so the 3DS menu is unchanged, with the platform-specific pieces (music
// backend, button rebinding) behind Hooks.
// ============================================================================
#include "menu.h"

#include <cstdio>
#include <cstring>

#include "../rendering/font.h"
#include "../game/math_lut.h"
#include "../game/config_apply.h"
#include "../game/enemy_spawns.h"   // ARCADE_ROSTER_READY
#include "../rendering/burst_styles.h"   // PICKUP_BURST_COUNT -- the Style coupling assert

namespace ts {

namespace {
// (WEB_GLOW_OPTS lived here for the Graphics screen's Web Glow row. Both
// consumers only ever test `web_glow != 0`, so the row's 3-way -> 2-way
// migration was cosmetic for the menu alone -- nothing behavioural was lost
// when the screen went, and a stale on-disk 2 still reads as "on".)

// The completion-gated STYLE control (docs/design/arcade_enemies.md §4.3).
// ONE row drives BOTH cfg fields -- enemy_set (the roster) and pickup_burst
// (the capsule/burst look) -- through the item's coupled pi2, so the player
// picks a whole STYLE rather than two knobs that can disagree. NO Hook and it
// must never gain one: both platforms honour it identically -- these are
// `game/` fields reached through config_apply, and neither backend even learns
// a second set exists -- so there is no capability that could be absent on one
// target.
//
// "2010" is a homage to Tsunami 2010 -- this engine's own roster IS the 2010
// game, so the option reads "2010" rather than "Classic". Display verbiage
// only: the internal EnemySet / PICKUP_BURST ids are unchanged.
const char* STYLE_OPTS[] = { "2010", "Arcade" };
// The "3D Style" row's labels, indexed by GameConfig::stereo_style (engine.h
// STEREO_STYLE_DEEP / STEREO_STYLE_CLASSIC). Deep is index 0 = the default.
const char* STEREO_OPTS[] = { "Deep", "Classic" };
// The "3D Style" row's label count must equal the style range, or the CHO row
// could cycle to an index with no label (or never reach a real style). Assert the
// coupling rather than assume it, exactly as the Style row does above.
static_assert(sizeof(STEREO_OPTS) / sizeof(STEREO_OPTS[0]) == STEREO_STYLE_COUNT,
              "3D Style coupling: STEREO_OPTS labels and STEREO_STYLE_COUNT must match");
// The Style row couples enemy_set and pickup_burst to one control, so their
// value ranges must match exactly or the coupling would write an out-of-range
// pickup_burst. Both are 2 (2010 / Arcade); assert it rather than assume it.
static_assert(ENEMY_SET_COUNT == PICKUP_BURST_COUNT,
              "Style coupling: enemy_set and pickup_burst must have equal ranges");

// Menu font stroke weights -- the `thickness` arg to writeAfont. The rendered
// stroke is thickness * the glyph legibility boost, and the per-char advance is
// (thickness + 1.3), so this is the menu's weight knob: raise it for a bolder
// menu. The pause-box fit in renderOverlay measures with these SAME constants
// (it used to hardcode the old literals), so a row drawn at MENU_ROW_TH is
// sized at MENU_ROW_TH -- the draw sites and the measure read these for exactly
// that reason and cannot drift apart.
constexpr float MENU_TITLE_TH = 0.14f;   // screen titles (was 0.12)
constexpr float MENU_ROW_TH   = 0.12f;   // item rows (was 0.1)


// Direction bits for the auto-repeat tracker (platform-neutral).
enum : unsigned { REP_UP = 1u, REP_DOWN = 2u, REP_LEFT = 4u, REP_RIGHT = 8u };

// The BIND row's prompt while it waits for input.
//
// "<choose button>", NOT "<press a button>": read at a glance the old string
// parses as an instruction about a specific button -- "PRESS THE A BUTTON" --
// and a player who took it that way bound everything to A (report, 2026-09-28).
// Both the draw site and the pause-box width measure use this constant so the
// measured width cannot drift from the drawn one.
constexpr const char* BIND_PROMPT = "<choose button>";
// What a row shows when its button has been taken by another action. It has
// to be WORDED rather than blank: an empty value reads as a rendering glitch,
// and the whole point of the steal is that the player can see which slot they
// just emptied and go fill it.
constexpr const char* BIND_NONE   = "<unbound>";

// Widest a row may be is the SCREEN itself. Rows are centred at cx and the
// full-screen path has no box to grow -- the pause overlay measures and grows its
// own (see renderOverlay / pauseBoxHalfWidth) -- so anything wider simply runs
// off both edges. Track titles made that reachable: the longest is now 20 bytes
// ("Gardening By Numbers" / "Digital Terror <Mod>", tied), so "Soundtrack  " + it
// is 32 characters, and the Album row's ordinal pushes "Album  " + that title +
// " 27/27" to 33 (the widest ordinal in the tree is 5 characters -- Tempest 4000
// reaches "27/27" -- so the total is the same whichever album is the worst), where
// a row carries 39 at ts 0.024 and only 33 at the 0.028 the desktop options screen
// uses (fewer rows -> bigger text). At 0.024 the longest title fits both rows (32
// and 33 under 39), and at 0.028 it now fits them too (32 and 33 against 33 -- the
// Album row exactly). What still overflows at 0.028 is a bare 25-char stem, which
// is what the cap is for now: the Soundtrack row leaves a value 21 and the Album
// row 26 once the label and the ordinal have taken their room, and 25 beats both.
// The cap stays, and titles are hand-authored data that can grow back past 39.
//
// Truncate the VALUE (never the label -- the label is what the row IS) to what
// the label leaves, and mark the cut with two dots so it reads as truncation and
// not punctuation, the way ui/touch_panel.cpp's fitName does. The advance law is
// linear in the character count (font.h afontWidth), so the limit is one divide
// and not a search -- AGENTS.md T1.
//
// `adv` is UI units per character at the row's text size, and BOTH row paths call
// this so the pause box cannot be measured against one string and drawn with
// another -- the same reason it measures with MENU_ROW_TH.
void capRowValue(char* val, const char* label, float adv) {
    if (!val[0]) return;
    constexpr float SCREEN_W = 1.3333f;                       // the shared UI space
    const int maxRow = (int)(SCREEN_W / adv + 0.25f);         // +0.25: afontWidth's tail
    const int room = maxRow - (int)std::strlen(label) - 2;    // the "  " between
    if ((int)std::strlen(val) <= room) return;
    if (room < 3) { val[0] = '\0'; return; }                  // label alone fills the row
    // Cut on a CHARACTER boundary: a title CAN carry a multi-byte UTF-8 sequence,
    // and splitting one mid-sequence draws mojibake where a truncation was meant.
    // No committed title does today -- the one that did ("Mind's Eye", U+2019) was
    // folded to ASCII on 2026-10-12 because the vector font has no glyph for it --
    // but titles are hand-authored data, so the guard is not hypothetical.
    int cut = room - 2;
    while (cut > 0 && (((unsigned char)val[cut]) & 0xC0) == 0x80) --cut;
    val[cut] = '.'; val[cut + 1] = '.'; val[cut + 2] = '\0';
}
// How long a captured button may be held before the capture aborts. Tap inside
// it and the button binds; keep holding and you are back where you started.
// Frames, matching the auto-repeat timings above (~0.5 s at 60 fps).
constexpr int HOLD_CANCEL_FRAMES = 30;

// Does this binding list name `name` as one of its buttons? Split on '+' so a
// combo ("DPAD_LEFT+CPAD_LEFT") is compared token by token -- a substring test
// would be wrong here, since DPAD_LEFT and CPAD_LEFT share "PAD_LEFT".
bool tokenIn(const std::string& binding, const char* name) {
    const size_t nl = std::strlen(name);
    size_t start = 0;
    for (;;) {
        const size_t plus  = binding.find('+', start);
        const size_t end   = (plus == std::string::npos) ? binding.size() : plus;
        if (end - start == nl && binding.compare(start, nl, name) == 0) return true;
        if (plus == std::string::npos) break;
        start = plus + 1;
    }
    return false;
}

// Take `name` out of a binding list and return true if anything was removed.
// The mirror of tokenIn, and it has to be token-wise for the same reason: a
// string erase of "DPAD_LEFT" from "DPAD_LEFT+CPAD_LEFT" would also eat the
// tail of a hypothetical "XDPAD_LEFT". Removing one token from a two-token
// movement binding leaves the other one bound, which is the right outcome --
// the player took the D-pad left, not the stick left.
bool tokenRemove(std::string& binding, const char* name) {
    if (!tokenIn(binding, name)) return false;
    std::string kept;
    size_t start = 0;
    for (;;) {
        const size_t plus = binding.find('+', start);
        const size_t end  = (plus == std::string::npos) ? binding.size() : plus;
        const std::string tok = binding.substr(start, end - start);
        if (!tok.empty() && tok != name) {
            if (!kept.empty()) kept += '+';
            kept += tok;
        }
        if (plus == std::string::npos) break;
        start = plus + 1;
    }
    binding = kept;
    return true;
}
} // namespace

void Menu::init(GameConfig* cfg, GameEngine* eng, const Hooks& hooks) {
    cfg_ = cfg; eng_ = eng; hooks_ = hooks;
    build();
}

void Menu::build() {
    auto A = [](const char* l, int act) {
        Item it{}; it.label = l; it.kind = Item::ACTION; it.target = act; return it; };
    auto SUB = [](const char* l, int scr) {
        Item it{}; it.label = l; it.kind = Item::SUBMENU; it.target = scr; return it; };
    auto TOG = [](const char* l, bool* b) {
        Item it{}; it.label = l; it.kind = Item::TOGGLE; it.pb = b; return it; };
    auto SLD = [](const char* l, int* i, int lo, int hi, int st) {
        Item it{}; it.label = l; it.kind = Item::SLIDER; it.pi = i; it.lo = lo; it.hi = hi; it.step = st; return it; };
    auto CHO = [](const char* l, int* i, const char* const* o, int n) {
        Item it{}; it.label = l; it.kind = Item::CHOICE; it.pi = i; it.opts = o; it.nopts = n; return it; };
    auto BND = [](const char* l, std::string* s) {
        Item it{}; it.label = l; it.kind = Item::BIND; it.ps = s; return it; };
    Item BACK{}; BACK.label = "Back"; BACK.kind = Item::BACK;

    const bool hasMusic = (hooks_.setMusicPaused != nullptr);
    const bool hasTracks = (hooks_.trackCount != nullptr && hooks_.trackName != nullptr
                            && hooks_.trackSelect != nullptr);
    const bool hasSfx = (hooks_.setSfxVolume != nullptr);
    // Stereo rows only where the platform can actually put two images on the
    // panel (see menu.h). Null hook or a false answer -> rows omitted.
    const bool hasStereo = (hooks_.hasStereo != nullptr) && hooks_.hasStereo();
    // The 800px row needs a panel that can show one wide picture (see menu.h).
    // Independent of hasStereo -- the New 2DS XL has no barrier but does take
    // wide mode -- so it is asked separately rather than folded into the above.
    const bool hasWide   = (hooks_.hasWideMode != nullptr) && hooks_.hasWideMode();
    // The Album row needs the whole album trio AND the track picker it writes
    // through; and it only exists if this card actually carries albums.
    const bool hasAlbums = (hasTracks && hooks_.albumCount != nullptr
                            && hooks_.albumName != nullptr
                            && hooks_.albumEntry != nullptr
                            && hooks_.albumCount() > 0);

    int n;
    // Boot
    n = 0;
    screens_[SCR_BOOT][n++] = A("Start Game", MENU_START_GAME);
    screens_[SCR_BOOT][n++] = SUB("Options", SCR_OPTIONS);
    screens_[SCR_BOOT][n++] = A("High Scores", MENU_SHOW_HIGHSCORES);
    screens_[SCR_BOOT][n++] = A("Quit", MENU_QUIT_APP);
    counts_[SCR_BOOT] = n;

    // Pause
    n = 0;
    screens_[SCR_PAUSE][n++] = A("Resume", MENU_RESUME);
    screens_[SCR_PAUSE][n++] = SUB("Options", SCR_OPTIONS);
    screens_[SCR_PAUSE][n++] = A("Quit to Menu", MENU_QUIT_TO_MENU);
    counts_[SCR_PAUSE] = n;

    // Options
    n = 0;
    if (hasAlbums) {
        Item it{}; it.label = "Album"; it.kind = Item::ALBUM; it.pi = &cfg_->soundtrack;
        screens_[SCR_OPTIONS][n++] = it;
    }
    if (hasTracks) {
        Item it{}; it.label = "Soundtrack"; it.kind = Item::TRACK; it.pi = &cfg_->soundtrack;
        screens_[SCR_OPTIONS][n++] = it;
    }
    if (hasMusic) {
        screens_[SCR_OPTIONS][n++] = TOG("Music", &cfg_->mod_music);
        screens_[SCR_OPTIONS][n++] = SLD("Music Volume", &cfg_->music_volume, 0, 100, 10);
        screens_[SCR_OPTIONS][n++] = TOG("Bonus Music", &cfg_->bonus_music);
    }
    if (hasSfx) screens_[SCR_OPTIONS][n++] = SLD("SFX Volume", &cfg_->sfx_volume, 0, 100, 10);
    // The Style toggle is COMPLETION-GATED: it appears only once the player has
    // reached the ENDING (GameConfig::arcade_unlocked). The focused default
    // experience ships without it; finishing the game reveals it as a single
    // selectable option. Gated here at build time; the frontends call rebuild()
    // the instant the unlock fires so it appears mid-session.
    if (cfg_->arcade_unlocked) {
        // ONE row drives the whole look: 2010 (this engine's own roster + its
        // own gold burst) vs Arcade (arcade roster + band-contrast burst).
        // pi = enemy_set is the source of truth; pi2 = pickup_burst is written
        // to the same value on every adjust (see adjust()'s CHOICE branch), so
        // the two can never disagree. Normalise pickup_burst to enemy_set here so
        // a legacy config that set them independently reads back as the Style
        // the row actually shows.
        cfg_->pickup_burst = cfg_->enemy_set;
        Item style = CHO("Style", &cfg_->enemy_set, STYLE_OPTS, ENEMY_SET_COUNT);
        style.pi2 = &cfg_->pickup_burst;
        screens_[SCR_OPTIONS][n++] = style;
    }
    // STEREO 3D rows -- only on a platform with a parallax barrier (hasStereo).
    // "3D Style" picks Deep (world zero-parallax plane pushed further back, so
    // nearer tube geometry reads more in front of the panel; the ship itself
    // stays behind the glass) vs Classic (the shipped look); "3D Depth" scales
    // the stereo STRENGTH (interocular separation) 0..100, independent of the
    // hardware 3D slider, which alone still decides mono vs stereo. Both write
    // straight into the config and apply live through applyLive() ->
    // applyConfigToEngine, so the world behind the pause menu re-renders the
    // instant you change them.
    if (hasStereo) {
        screens_[SCR_OPTIONS][n++] = CHO("3D Style", &cfg_->stereo_style,
                                         STEREO_OPTS, STEREO_STYLE_COUNT);
        screens_[SCR_OPTIONS][n++] = SLD("3D Depth", &cfg_->stereo_depth,
                                         0, STEREO_DEPTH_MAX, 10);
    }
    // THE 800PX (WIDE) ROW -- only on a panel that can show one wide picture
    // (hasWideMode), and off by default. It picks the DISPLAY MODE, not the 3D
    // look above: with this on and the hardware 3D slider snapped down the top
    // screen shows one 800x240 picture instead of the two eyes' 400x240 pair,
    // and raising the slider gives stereo back whatever this row says. The
    // slider alone decides, so the row can never strand a console in wide mode.
    if (hasWide) screens_[SCR_OPTIONS][n++] = TOG("800px Mode", &cfg_->wide_800);
    // NO "Pickup Detail" ROW, and that is deliberate -- see constants.h
    // PICKUP_DETAIL_*. Auto is the shipped behaviour; Full exists only so the
    // LOD can be A/B'd in one session, and it is a CONFIG-ONLY instrument like
    // burst_test rather than a menu row. On a 1080p-or-larger display the LOD
    // never fires, so the row would have been a dead knob on the PC -- exactly
    // the thing this menu's own Hooks rule refuses to show.
    // THE ONE SAFETY CONTROL, and the reason it is on a menu at all.
    // docs/AUDIO_REACTIVE_SPEC.md §9.2 (save_load.h's photosensitive_safe field
    // carries the same wording): "safety, never a preference -- beat-synced
    // full-screen brightness modulation is the textbook seizure trigger."
    // Every other
    // presentation knob moved to the config file when the Graphics screen was
    // removed; this one did NOT, because config-file-only would mean a
    // photosensitive player needs a PC and a card reader before they can safely
    // start the game. It had no row before this -- it was config-only by
    // oversight rather than by decision. Do not "tidy" it into the config.
    screens_[SCR_OPTIONS][n++] = TOG("Photosensitive Safe", &cfg_->photosensitive_safe);
    if (hooks_.rebindable) screens_[SCR_OPTIONS][n++] = SUB("Controls", SCR_CONTROLS);
    screens_[SCR_OPTIONS][n++] = BACK;
    counts_[SCR_OPTIONS] = n;


    // Controls (only built when the platform can rebind)
    n = 0;
    if (hooks_.rebindable) {
        screens_[SCR_CONTROLS][n++] = BND("Shoot", &cfg_->controls.shoot);
        screens_[SCR_CONTROLS][n++] = BND("Jump", &cfg_->controls.jump);
        screens_[SCR_CONTROLS][n++] = BND("Tremor", &cfg_->controls.tremor);
        screens_[SCR_CONTROLS][n++] = BND("Zapper", &cfg_->controls.zapper);
        screens_[SCR_CONTROLS][n++] = BND("Pause", &cfg_->controls.pause);
        // The viewpoint cycle was hardcoded to SELECT on both targets, so it
        // was both undiscoverable and stuck. It is a row like any other now --
        // and because binding a button TAKES it from whichever row held it,
        // putting this somewhere else is what frees SELECT up: the row shows
        // "<unbound>" until something else claims it.
        screens_[SCR_CONTROLS][n++] = BND("Change Viewpoint", &cfg_->controls.cycle_view);
        screens_[SCR_CONTROLS][n++] = BND("Move Left", &cfg_->controls.move_left);
        screens_[SCR_CONTROLS][n++] = BND("Move Right", &cfg_->controls.move_right);
        screens_[SCR_CONTROLS][n++] = TOG("Invert Movement", &cfg_->controls.invert_move);
        // Restores the code defaults in save_load.h's ControllerMap, not a copy
        // of the bundled JSON template: the struct's initialisers are the
        // single source of truth for what "default controls" means, so a
        // default changed in code cannot disagree with what this row writes.
        // This is the escape hatch for a player who has bound themselves out
        // of a playable layout -- before it, the only way back was deleting
        // the config file by hand.
        { Item rst{}; rst.label = "Reset to Defaults"; rst.kind = Item::RESET;
          screens_[SCR_CONTROLS][n++] = rst; }
        screens_[SCR_CONTROLS][n++] = BACK;
    }
    counts_[SCR_CONTROLS] = n;
}

void Menu::push(int screen) { if (depth_ < 8) { stack_[depth_] = screen; sel_[depth_] = 0; depth_++; } }
void Menu::pop() { if (depth_ > 0) { depth_--; saveReq_ = true; } }
void Menu::openBoot()  { depth_ = 0; push(SCR_BOOT); fadeScreens_ = true; pendingKind_ = 0; }
void Menu::openPause() { depth_ = 0; push(SCR_PAUSE); fadeScreens_ = false; pendingKind_ = 0; }

void Menu::applyLive() {
    if (!eng_) return;
    // The engine-field half is exactly the boot-time sync, so it goes through
    // the same function rather than a second hand-maintained copy that could
    // drift from it (config_apply.h).
    applyConfigToEngine(*cfg_, *eng_);
    if (hooks_.setMusicVolume) hooks_.setMusicVolume(cfg_->music_volume * 0.01f);
    if (hooks_.setMusicPaused) hooks_.setMusicPaused(!cfg_->mod_music);
    if (hooks_.setSfxVolume)   hooks_.setSfxVolume(cfg_->sfx_volume * 0.01f);
}

// One button, one action -- by TAKING, not by refusing.
//
// A captured button that another row owns is moved here, and the row it came
// from is left UNBOUND. This is how every control remapper a player has ever
// used behaves; the refusal it replaces made a re-layout a two-step dance the
// UI never explained, and told you about the button instead of about the row
// you had to go edit.
//
// The trap the refusal used to cite is real, but it belongs in the resolver
// and it is handled there now. Taking A away from Shoot leaves Shoot empty,
// and if the front end answered an empty binding with a hardcoded fallback
// key you were back to two actions on one button, invisibly -- the exact
// failure the refusal was preventing. So main_3ds.cpp's resolveButtons reads
// an empty binding as NO KEY, with one exception: the guaranteed
// START-opens-the-menu floor, which applies only while nothing else owns
// START. Splitting it this way keeps the invariant (one button, one action)
// without making the menu refuse the thing the player asked for.
//
// The consequence the player owns: an unbound row does nothing. That is why
// the row SAYS "<unbound>" rather than going blank, and why the Controls
// screen keeps its "Reset to Defaults" row -- the escape hatch for anyone
// who binds themselves out of a playable layout.
void Menu::commitBind(int scr, int sel, const char* name) {
    Item& cur = screens_[scr][sel];
    for (int i = 0; i < counts_[scr]; ++i) {
        Item& other = screens_[scr][i];
        if (other.kind != Item::BIND || other.ps == cur.ps) continue;
        if (tokenRemove(*other.ps, name)) controlsChanged_ = true;
    }
    if (*cur.ps != name) {
        *cur.ps = name;
        controlsChanged_ = true;
    }
    saveReq_ = true;
}

// The shipped control layout is ControllerMap's own member initialisers
// (save_load.h), so this cannot drift from a default changed in code. The
// player's OTHER settings are left alone: this resets controls, not the box.
void Menu::resetBinds() {
    cfg_->controls = ControllerMap{};
    controlsChanged_ = true;
    saveReq_ = true;
}

void Menu::adjust(Item& it, int dir) {
    if (it.kind == Item::SLIDER) {
        int v = *it.pi + dir * it.step;
        if (v < it.lo) v = it.lo;
        if (v > it.hi) v = it.hi;
        *it.pi = v;
    } else if (it.kind == Item::CHOICE) {
        int v = (*it.pi + dir + it.nopts) % it.nopts;
        *it.pi = v;
        if (it.pi2) *it.pi2 = v;   // coupled field (Style -> pickup_burst)
    } else if (it.kind == Item::TRACK) {
        // Cycle only the SELECTABLE rows. The base skips the gated MOD chiptunes
        // while locked; the stored index stays ABSOLUTE (cfg.soundtrack is an
        // absolute list index), so only the cycling range is offset -- the
        // album entries the field points at never move.
        const int n = hooks_.trackCount ? hooks_.trackCount() : 0;
        const int base = hooks_.trackSelectBase ? hooks_.trackSelectBase() : 0;
        const int sel = n - base;
        if (sel > 0) {
            int pos = *it.pi - base;
            if (pos < 0) pos = 0;              // a locked MOD index snaps to the first selectable
            pos = (pos + dir + sel) % sel;
            *it.pi = pos + base;
            if (hooks_.trackSelect) hooks_.trackSelect(*it.pi);
        }
    } else if (it.kind == Item::ALBUM) {
        // Cycles ALBUMS ONLY, plus one "Off" stop -- na+1 positions, with Off
        // at index na. Off is the only way back to the loose tracks from this
        // row, and it lands on entry 0 (the first embedded song) rather than
        // remembering a previous loose pick: this row's whole job is albums,
        // and a hidden memory of "the track you had before" is state the
        // player cannot see.
        const int na = hooks_.albumCount ? hooks_.albumCount() : 0;
        if (na > 0) {
            const int cur = albumOfEntry(*it.pi);              // -1 when none
            int pos = (cur < 0) ? na : cur;                    // na == the Off stop
            pos = (pos + dir + (na + 1)) % (na + 1);
            const int entry = (pos == na) ? 0 : hooks_.albumEntry(pos);
            if (entry >= 0) {
                *it.pi = entry;
                if (hooks_.trackSelect) hooks_.trackSelect(entry);
            }
        }
    } else if (it.kind == Item::TOGGLE) {
        *it.pb = !*it.pb;
    }
    applyLive();
}

int Menu::activate(Item& it) {
    switch (it.kind) {
        case Item::ACTION:
            // Start Game / High Scores leave the title screen: fade first, hand
            // the action back when the fade-out completes (update()). Quit is
            // immediate.
            if (fadeScreens_ &&
                (it.target == MENU_START_GAME || it.target == MENU_SHOW_HIGHSCORES)) {
                pendingKind_ = 3; pendingArg_ = it.target;
                screenFade().fadeOut(FADE_MENU_SCREEN);
                return MENU_NONE;
            }
            return it.target;
        case Item::SUBMENU:
            if (fadeScreens_) { pendingKind_ = 1; pendingArg_ = it.target; screenFade().fadeOut(FADE_MENU_SCREEN); return MENU_NONE; }
            push(it.target); return MENU_NONE;
        case Item::BACK:
            if (fadeScreens_) { pendingKind_ = 2; screenFade().fadeOut(FADE_MENU_SCREEN); return MENU_NONE; }
            pop(); return MENU_NONE;
        case Item::TOGGLE:  *it.pb = !*it.pb; applyLive(); return MENU_NONE;
        case Item::BIND:    binding_ = true; pendingBind_.clear(); holdFrames_ = 0; return MENU_NONE;
        case Item::RESET:   resetBinds(); return MENU_NONE;
        case Item::CHOICE:  adjust(it, +1); return MENU_NONE;
        case Item::TRACK:   adjust(it, +1); return MENU_NONE;
        case Item::ALBUM:   adjust(it, +1); return MENU_NONE;
        default: return MENU_NONE;
    }
}

int Menu::update(const Input& raw) {
    if (depth_ == 0) return MENU_NONE;

    // A deferred screen change: perform it the moment the shared fade has
    // reached black (it then fades back in on its own). Input is ignored
    // while a fade-out is in flight so a second press cannot queue behind it.
    if (pendingKind_ != 0) {
        if (screenFade().takeCompleted(FADE_MENU_SCREEN)) {
            const int kind = pendingKind_, arg = pendingArg_;
            pendingKind_ = 0;
            if (kind == 1) push(arg);
            else if (kind == 2) { if (depth_ <= 1) pop(); else pop(); }
            else if (kind == 3) return arg;
        }
        return MENU_NONE;
    }
    if (screenFade().fadingOut()) return MENU_NONE;

    int scr = stack_[depth_ - 1];
    int& sel = sel_[depth_ - 1];
    int cnt = counts_[scr];
    if (cnt <= 0) { pop(); return MENU_NONE; }

    if (binding_) {                                   // capture a button for a BIND
        repeatMask_ = 0; repeatTick_ = 0;             // never auto-repeat a capture
        if (raw.cancelCapture) {
            binding_ = false; pendingBind_.clear(); holdFrames_ = 0;
            return MENU_NONE;
        }
        if (raw.capturedButton) {
            // TAP BINDS, HOLD CANCELS. The decision cannot be made on the
            // leading edge: B is both the menu's back key and a bindable
            // button, and cancelling on B's press meant B could never be
            // bound to anything (report, 2026-09-28). Deferring to release
            // makes every button bindable and keeps a held button as the
            // "get me out of here" gesture.
            pendingBind_ = raw.capturedButton;
            holdFrames_  = 0;
            return MENU_NONE;
        }
        if (!pendingBind_.empty()) {
            if (raw.heldButton) {                     // still down -- may still become a cancel
                if (++holdFrames_ >= HOLD_CANCEL_FRAMES) {
                    binding_ = false; pendingBind_.clear(); holdFrames_ = 0;
                }
                return MENU_NONE;
            }
            commitBind(scr, sel, pendingBind_.c_str());
            binding_ = false; pendingBind_.clear(); holdFrames_ = 0;
        }
        return MENU_NONE;
    }

    Input in = raw;

    // D-pad auto-repeat, synthesized into the edge flags. Without it the
    // Soundtrack row -- an Item::TRACK stepped one entry at a time (adjust(),
    // above), 68 entries on the shipped card -- would take dozens of discrete
    // presses to cross. Hold ~0.4 s, then ~8 steps/s, accelerating to ~30/s
    // after another second -- so a nudge is still exactly one step, but
    // crossing the whole list takes a few seconds.
    // (This used to cite the Graphics screen's 0..300 Glow Strength slider;
    // that row went with the screen -- the widest surviving rows are the two
    // 0..100/step-10 volume sliders, so the track list is now the case that
    // justifies the accelerating tier. Do not shrink it back to a slider's
    // worth of range.)
    {
        const unsigned rep = (in.upHeld    ? REP_UP    : 0u)
                           | (in.downHeld  ? REP_DOWN  : 0u)
                           | (in.leftHeld  ? REP_LEFT  : 0u)
                           | (in.rightHeld ? REP_RIGHT : 0u);
        if (rep != repeatMask_) { repeatMask_ = rep; repeatTick_ = 0; }
        else if (rep) {
            ++repeatTick_;
            constexpr int DELAY = 24;                       // frames before first repeat
            const int period = (repeatTick_ > DELAY + 60) ? 2 : 7;
            if (repeatTick_ > DELAY && (repeatTick_ - DELAY) % period == 0) {
                if (rep & REP_UP)    in.up = true;
                if (rep & REP_DOWN)  in.down = true;
                if (rep & REP_LEFT)  in.left = true;
                if (rep & REP_RIGHT) in.right = true;
            }
        }
    }

    if (in.up)      sel = (sel - 1 + cnt) % cnt;
    if (in.down)    sel = (sel + 1) % cnt;
    if (in.left)    adjust(screens_[scr][sel], -1);
    if (in.right)   adjust(screens_[scr][sel], +1);
    if (in.confirm) return activate(screens_[scr][sel]);
    if (in.back) {                                    // back / dismiss root
        if (depth_ <= 1) {
            // The BOOT screen is the application root: there is nothing to
            // go back to, so B is a no-op here. Dismissing it drops to
            // depth 0, and the 3DS front end's "menu closed this frame"
            // fall-through then renders the GAMEPLAY frame -- which, with
            // the engine still carrying lives < 0 from the previous game
            // over, flashes the GAME OVER screen for one frame before the
            // menu reopens. Keep the title up. (The PAUSE root still
            // dismisses: it sits over a live world that ramps out.)
            if (stack_[depth_ - 1] == SCR_BOOT) return MENU_NONE;
            pop();
            return MENU_NONE;
        }
        if (fadeScreens_) { pendingKind_ = 2; screenFade().fadeOut(FADE_MENU_SCREEN); return MENU_NONE; }
        pop();
    }
    return MENU_NONE;
}

// Which album does this track-list ENTRY select, or -1? Scanned rather than
// asked, because albumCount is single digits and this saves a sixth hook on
// every frontend. cfg.soundtrack is the single source of truth for both the
// Album row and the Soundtrack row -- see the Hooks comment in menu.h.
int Menu::albumOfEntry(int entry) const {
    if (!hooks_.albumCount || !hooks_.albumEntry) return -1;
    const int na = hooks_.albumCount();
    for (int a = 0; a < na; ++a)
        if (hooks_.albumEntry(a) == entry) return a;
    return -1;
}

void Menu::valueText(const Item& it, char* out, int n) const {
    switch (it.kind) {
        case Item::TOGGLE: std::snprintf(out, n, "%s", *it.pb ? "On" : "Off"); break;
        case Item::SLIDER: std::snprintf(out, n, "%d", *it.pi); break;
        case Item::CHOICE: std::snprintf(out, n, "%s", it.opts[*it.pi % it.nopts]); break;
        case Item::TRACK:  std::snprintf(out, n, "%s",
                               hooks_.trackName ? hooks_.trackName(*it.pi) : ""); break;
        case Item::ALBUM: {
            const int a = albumOfEntry(*it.pi);
            if (a < 0) { std::snprintf(out, n, "Off"); break; }
            // The "t/N" is the LEVEL SYNC made visible: the album is spread
            // over the 100 levels one contiguous band per track, so this
            // counts up as the player climbs. -1 until the worker has opened
            // one (it settles ~150 ms after the pick), and the bare name is
            // the right thing to show meanwhile.
            const int nt = hooks_.albumTrackCount ? hooks_.albumTrackCount(a) : 0;
            const int t  = hooks_.albumCurrentTrack ? hooks_.albumCurrentTrack() : -1;
            // The NAME beside the ordinal is the AUDIBLE TRACK's title, not the
            // album's. The album's own name is already on screen one row down --
            // the Soundtrack row reads the SAME cfg.soundtrack and shows it as
            // "Album: <name>" -- so repeating it here said nothing the next row
            // did not, while the track actually playing appeared nowhere in the
            // menu. It comes from the DISPLAY accessor and is never a key: this
            // row still writes cfg.soundtrack through the album ENTRY index.
            //
            // No "NN " prefix, unlike the touch panel's album rows: "t/N" already
            // numbers this track, and two numbers on one row is one too many.
            //
            // With no title hook (a frontend that has no album map) or no track
            // loaded yet, the bare album name is what shows -- the existing
            // meanwhile-state, and not a dead row.
            if (nt > 0 && t >= 0 && hooks_.albumTrackDisplay)
                std::snprintf(out, n, "%s %d/%d", hooks_.albumTrackDisplay(a, t), t + 1, nt);
            else
                std::snprintf(out, n, "%s", hooks_.albumName(a));
            break;
        }
        case Item::BIND:   std::snprintf(out, n, "%s",
                               it.ps->empty() ? BIND_NONE : it.ps->c_str()); break;
        default: out[0] = '\0';
    }
}

void Menu::render(TsRenderer r, int frame) {
    if (depth_ == 0) return;
    int scr = stack_[depth_ - 1];
    int cnt = counts_[scr];

    static const char* TITLES[SCR_COUNT] = { "t2k", "paused", "options",
                                             "controls" };

    // ---- THE BOOT SCREEN IS THE TITLE SCREEN -------------------------------
    // It gets the animated logo backdrop (docs/design/title_logo.md) through
    // the seam's title pair instead of the plain UI pair; every other screen
    // (pause / options / controls) is unchanged. ONE hook, shared by
    // both frontends, because both reach the boot menu the same way
    // (main.cpp initMenu / main_3ds.cpp's MENU-state openBoot) -- which is also
    // why neither main file needed touching, and why the two targets cannot end
    // up with different title screens.
    //
    // THE "t2k" TEXT ROW IS DROPPED HERE, AND ONLY HERE. The logo IS
    // the title: drawing a vector-font restatement of it directly over the
    // wordmark was redundant and, at the design doc's framing (centred ~29%
    // down), physically on top of it. Looked at on both backends before
    // deciding. The window title, the credits scroller and every other place
    // the game says its name are untouched -- see DOCTRINE.md's de-branding note,
    // player-visible text keeps its identity.
    const bool titleScreen = (scr == SCR_BOOT) && (eng_ != nullptr);
    // The shared front-end fade dims this frame (logo, chamber and text alike)
    // on every backend the same way; the front end steps it once per frame.
    ts_render_fade(r, screenFade().level());
    if (titleScreen) ts_render_title_begin(r, *eng_);
    else             ts_render_ui_begin(r);

    if (!titleScreen)
        writeAfont(TITLES[scr], 0.6666f, 0.9f, 0.05f, 0.06f, 0.0f, MENU_TITLE_TH,
                   0.5f, 0.7f, 1.0f, 0.9f, true, false, 0, 0, 1.0f);

    // The boot list starts BELOW the logo. The wordmark spans y 0.535..0.885
    // at its widest breathe -- LOGO_CY 0.71 +- 0.5 * LOGO_SPAN_Y * (1 +
    // BREATHE_REL), the same extreme the clearance static_asserts in
    // logo_geometry.h check. LOGO_SPAN_Y is DERIVED from the generated art
    // bounds (logo::Y_MIN/Y_MAX), so a redrawn glyph moves it; re-read it
    // there rather than reproducing a literal here. 0.44 clears it with room
    // for the glow halo. Other screens keep the layout they have always had.
    const float rowsY = titleScreen ? 0.44f : 0.80f;
    float step = (cnt > 8) ? 0.058f : 0.075f;   // tighten when many items
    // Keep the last row above the footer line below, whose glyphs reach
    // y = 0.13. The 3DS Options list is 13 rows once Arcade is unlocked; at the
    // fixed step its "Back" would be drawn through the updater's status.
    constexpr float LAST_ROW_Y = 0.162f;
    if (cnt > 1 && rowsY - (float)(cnt - 1) * step < LAST_ROW_Y)
        step = (rowsY - LAST_ROW_Y) / (float)(cnt - 1);
    const float ts = (cnt > 8) ? 0.024f : 0.028f;
    drawRows(r, frame, scr, 0.6666f, rowsY, step, ts, 1.0f);
    // THE FOOTER: one line at the bottom of the full-screen menu, supplied by
    // the platform (the 3DS updater's state). Display only -- it never takes an
    // input, so it cannot be mistaken for a row.
    if (hooks_.footerText) {
        const char* line = hooks_.footerText();
        if (line && line[0]) {
            // DRAWN AT THE BOOT MENU'S OWN SIZE, centred under it, AND NO WIDER
            // THAN THE MENU: every line is capped to the widest boot row ("High
            // Scores", 11 glyphs at the 4-item size) measured with afontWidth,
            // so a long status shrinks to the menu's width instead of sticking
            // out past it. Short lines keep the menu's glyph size and sit
            // centred like the rows themselves. y is the glyph's bottom edge;
            // 0.09 keeps it in the lower band.
            const float th = MENU_ROW_TH;              // the menu's own weight
            const int n = (int)std::strlen(line);
            const float span = (th + 1.3f) * ((float)n - 0.25f);
            const float menuW = afontWidth(11, 0.028f, MENU_ROW_TH);
            float sx = 0.028f;                         // the boot menu's own size
            const float fitSx = menuW / span;
            if (sx > fitSx) sx = fitSx;
            // GLOW IN AND OUT LIKE THE DEMO WORD. A slow alpha breath at
            // demo_overlay's ~3.9 s period, INDEPENDENT of the soundtrack/FFT:
            // the additive text over the tube was reading the beat from behind
            // it, and this gives the line its own rhythm. The phase is wrapped
            // into one period before the LUT sees it (fastSin's error grows
            // with |rad|), exactly as the demo overlay does.
            constexpr float TWO_PI    = 6.28318531f;
            constexpr float GLOW_RATE = 0.0016f;       // ~3.9 s period
            const int tms = eng_ ? eng_->time : frame;
            const float ph = (float)(tms % (int)(TWO_PI / GLOW_RATE)) * GLOW_RATE;
            const float pulse = 0.72f + 0.28f * ts::fastSin(ph);
            writeAfont(line, 0.6666f, 0.09f, sx, sx * 1.25f, 0.0f, th,
                       0.6f, 0.8f, 1.0f, pulse, true, false, 0, 0, 1.0f);
        }
    }
    if (titleScreen) ts_render_title_end(r);
    else             ts_render_ui_end(r);
}

// The screen's item list, title excluded: one body shared by the full-screen
// path and the pause overlay so the two can never format a row differently.
void Menu::drawRows(TsRenderer, int frame, int scr, float cx, float rowsY,
                    float step, float ts, float alphaMul) {
    int sel = sel_[depth_ - 1];
    int cnt = counts_[scr];
    float y = rowsY;
    // 48: the longest value is a 20-byte title plus its " t/N" ordinal
    // ("Gardening By Numbers 27/27" = 26, +NUL = 27). The 21 bytes
    // left over are headroom, not slack to reclaim: titles are hand-authored
    // data that can grow, and this is sized for the worst case, not today's.
    char val[48], line[96];
    const float rowAdv = (MENU_ROW_TH + 1.3f) * ts;   // UI units per character
    for (int i = 0; i < cnt; ++i) {
        const Item& it = screens_[scr][i];
        valueText(it, val, sizeof(val));
        capRowValue(val, it.label, rowAdv);
        if (val[0]) std::snprintf(line, sizeof(line), "%s  %s", it.label, val);
        else        std::snprintf(line, sizeof(line), "%s", it.label);

        bool cursor = (i == sel);
        float pulse = cursor ? (0.7f + 0.3f * ts::fastSin(frame * 0.15f)) : 0.6f;
        float cr = cursor ? 1.0f : 0.7f;
        float cg = cursor ? 1.0f : 0.7f;
        float cb = cursor ? 0.3f : 0.7f;
        if (binding_ && cursor) { cr = 1.0f; cg = 0.3f; cb = 0.3f;
            std::snprintf(line, sizeof(line), "%s  %s", it.label, BIND_PROMPT); }
        writeAfont(line, cx, y, ts, ts * 1.25f, 0.0f, MENU_ROW_TH,
                   cr, cg, cb, pulse * alphaMul, true, false, 0, 0, 1.0f);
        y -= step;
    }
}

// The PAUSE OVERLAY (ui/pause_fx.h): the pause/options rows drawn INSIDE the
// frost box over the frozen, melting world. Owns no frame — the caller
// brackets it (ts_render_pause_menu_begin / ts_render_pause_frame), exactly
// like the boot screen's menu text rides the title bracket. Everything ramps
// with the shared pause_fx so the whole pause lerps in as one.
void Menu::renderOverlay(TsRenderer r, int frame) {
    if (depth_ == 0) return;
    const int scr = stack_[depth_ - 1];
    static const char* TITLES[SCR_COUNT] = { "t2k", "paused", "options",
                                             "controls" };
    // FIT THE GLASS TO THE WIDEST ROW BEFORE DRAWING ANYTHING. Rows are
    // "<label>  <value>" and a soundtrack value runs to 36 bytes (a 30-byte
    // title plus its " t/N"), so a fixed box cannot hold every screen --
    // "soundtrack  13_flossiesfrolic" ran straight out through the border.
    // Measured with the font's own advance law (font.h afontWidth) at the exact
    // size and thickness drawRows will use, so what is measured is what is drawn.
    // 1.0 until a screen change actually starts a stretch, so a menu with no
    // engine (no measurement possible) draws exactly as it always did.
    float textIn = 1.0f;
    if (eng_) {
        const int cnt = counts_[scr];
        const float rowSx = 0.024f, rowTh = MENU_ROW_TH;
        float widest = afontWidth((int)std::strlen(TITLES[scr]), 0.042f, MENU_TITLE_TH);
        char val[48], line[96];
        for (int i = 0; i < cnt; ++i) {
            const Item& it = screens_[scr][i];
            valueText(it, val, sizeof(val));
            // Same cap drawRows applies, at the size drawRows uses for this path,
            // so the glass is sized for the string that is actually drawn.
            capRowValue(val, it.label, (rowTh + 1.3f) * rowSx);
            if (val[0]) std::snprintf(line, sizeof(line), "%s  %s", it.label, val);
            else        std::snprintf(line, sizeof(line), "%s", it.label);
            // The binding prompt is the widest a Controls row ever gets
            // (BIND_NONE is shorter), and it is the same constant the draw
            // site uses, so the box cannot be measured against one string and
            // drawn with another.
            const int extra = (it.kind == Item::BIND)
                              ? (int)std::strlen(BIND_PROMPT) + 2 : 0;
            const float w = afontWidth((int)std::strlen(line) + extra, rowSx, rowTh);
            if (w > widest) widest = w;
        }
        // GLIDE between screens rather than snapping. Entering Options is a
        // ~40% width jump; the rows swap at once anyway, but a box that leaps
        // with them reads as a glitch. Eased on the WALL CLOCK (engine.time,
        // which both front-ends set every frame) rather than per frame, so a
        // 40 fps handheld and a 60 fps desktop take the same time -- the
        // Aesthetic Contract's "timing is an invariant". The first frame of a
        // pause arrives at full size: there is nothing to glide from.
        //
        // Width and height are eased together, with ONE easing factor, so the
        // glass never grows one way before the other -- a box that stretched
        // down while its sides lagged would read as a smear.
        const float targetHW = pauseBoxHalfWidth(widest);
        const float targetHH = pauseBoxHalfHeight(cnt);
        const int   now = eng_->time;
        const int   dt  = (boxLastMs_ < 0) ? 0 : (now - boxLastMs_);
        boxLastMs_ = now;
        const int   dtMs = dt < 0 ? 0 : (dt > 50 ? 50 : dt);
        constexpr float BOX_GLIDE_MS = 160.0f;
        // Snap when there is nothing to glide FROM: the first frame of a pause,
        // or either half never having been measured.
        const bool snap = eng_->pause_box_hw <= 0.0f || eng_->pause_box_hh <= 0.0f
                      || eng_->pause_fx < 0.995f;
        float k = 1.0f;
        if (!snap) {
            k = (float)dtMs / BOX_GLIDE_MS;
            if (k > 1.0f) k = 1.0f;
        }
        const float prevHW = eng_->pause_box_hw;
        eng_->pause_box_hw += (targetHW - eng_->pause_box_hw) * k;
        eng_->pause_box_hh += (targetHH - eng_->pause_box_hh) * k;

        // THE TEXT WAITS FOR THE GLASS (ui/pause_fx.h, the stretch stage). The
        // rows swap at once but the glass eases to its new width, so for the
        // ~190 ms this build takes to close the Options width step the widest row
        // hung outside the box -- measured 48 px per side at 400x240, 175 px at
        // 1080p. The rows now hold at zero alpha until the glass has stretched
        // past them and then fade in over the rest of the stage; the fractions and
        // their derivations are in pause_fx.h next to the box constants, not here.
        //
        // RE-TRIGGER ON WIDTH GROWTH ONLY, deliberately:
        //  * snap (the first frames of a pause, or a pause that has not finished
        //    ramping in) FORCES the stage to 1. On that path k == 1, so the glass
        //    jumps straight to its target and there is nothing to wait for -- a
        //    fast pause -> Options costs no extra delay at all.
        //  * A screen change that makes the glass SMALLER does not re-hold. The
        //    text is already inside a smaller box's target, and re-holding on
        //    every page turn (Options -> Controls -> Options) would read as lag
        //    on a transition where nothing ever sticks out.
        //  * Height is NOT a re-trigger, unlike width. The rows are laid out
        //    from the CURRENT hh (boxRowY(hh)), so the layout rides the glass as
        //    it grows and the last row can only ever lose its BOX_BOTTOM_PAD of
        //    clearance -- 0.01 UI (~2 px at 240p) for the pause -> Controls
        //    height step, against the 48 px the width step was throwing outside.
        //    Holding 224 ms on every turn to Controls to hide 2 px is the trade
        //    the bullet above exists to refuse.
        //
        // ...AND THE HOLD ENDS WHEN THE GLASS STOPS GROWING. The hold has one
        // job: cover the frames on which the widest row sticks out past a glass
        // that is still easing outward. Once the glass is not moving outward
        // there is nothing left to wait for, and paying the rest of the hold is
        // actively wrong, because the staged batch is what fades out with the
        // box -- the pool is deliberately never cleared on close (see the pause
        // block in t2k_3ds/src/platform_3ds/main_3ds.cpp and flushPauseText in
        // t2k_pc/src/rendering/vk_scene.cpp), so a batch staged while the rows
        // are still held leaves the glass fading out with NO text in it, the
        // symptom those notes record as previously fixed. Pausing, entering
        // Options and resuming inside the hold did exactly that: measured on the
        // PC build 2026-10-12, the last staged batch had textIn 0.0000 and the
        // whole 240 ms ramp-out flushed a textless batch.
        //
        // The glass's own motion is the signal, not the pause ramp. The Menu
        // cannot see the ramp fall: both front-ends stop calling renderOverlay
        // the frame the menu closes -- the pause block re-tests menu.active()
        // after menu.update() precisely so the batch is NOT wiped -- so every
        // overlay frame of a held stretch runs with pause_fx already pinned at
        // 1.0000 (same measurement). A remembered previous pause_fx would never
        // fire; the glass is what this function can actually observe, and it is
        // the thing the hold is about.
        //
        // A glass easing DOWN cannot strand text outside it: the target is
        // pauseBoxHalfWidth(widest), which is widest/2 + BOX_PAD_X unless it is
        // clamped, so shrinking toward it stays past the widest row the whole
        // way. A frame that advanced no wall time moved nothing and must not
        // end the hold, so dtMs == 0 counts as growth. One scalar compare, no
        // loop (AGENTS.md 3b T1/T2).
        const bool glassGrew = eng_->pause_box_hw > prevHW || dtMs == 0;
        if (snap) {
            boxStretch_ = 1.0f;
        } else if (targetHW > boxTargetHW_ + BOX_TARGET_EPS) {
            boxStretch_ = 0.0f;
        } else if (!glassGrew) {
            boxStretch_ = 1.0f;
        }
        boxTargetHW_ = targetHW;
        boxStretch_ += (float)dtMs / BOX_STRETCH_MS;
        if (boxStretch_ > 1.0f) boxStretch_ = 1.0f;
        textIn = pauseBoxTextIn(boxStretch_);
    }
    // Emitted at FULL alpha AS FAR AS THE PAUSE RAMP IS CONCERNED: that ramp is
    // applied once, by the backend, when it flushes the staged batch
    // (ui/pause_fx.h). Multiplying it here as well would square it -- and, worse,
    // would make the ramp-OUT impossible, since nothing re-emits these rows once
    // the menu has closed. `textIn` is a SECOND, independent factor and does not
    // square anything: it is a stage of the box's own stretch, it reaches 1 well
    // before the box settles, and it is only ever below 1 while the menu is open
    // and re-emitting every frame, so the ramp-out is untouched.
    //
    // The rows are laid out at the SAME half-height the backends build the
    // glass from, so the last row cannot sit outside it. With no engine (no
    // measurement possible) this falls back to the minimum, which is the
    // layout this box has always had.
    const float hh = pauseBoxHH(eng_ ? eng_->pause_box_hh : 0.0f);
    writeAfont(TITLES[scr], BOX_CX, boxTitleY(hh), 0.042f, 0.052f, 0.0f, MENU_TITLE_TH,
               0.5f, 0.7f, 1.0f, 0.9f * textIn, true, false, 0, 0, 1.0f);
    drawRows(r, frame, scr, BOX_CX, boxRowY(hh), BOX_ROW_DY, 0.024f, textIn);
}

} // namespace ts
