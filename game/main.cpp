// Pulse: the game. Title, song select, play and results screens, with the PS VR2 headset and the Sense
// controllers as sabers on the console; on a PC it opens a window and the bot or the mouse plays.
//   desktop: game [--songs DIR]... [--diff easy|medium|hard|extreme] [--vr] [--bot] [--mouse]
//            game song.mp3 map.pulse [...]   plays that song straight away
//            --screen title|select|results --shot SECONDS file.ppm   writes one frame; --video out.mp4 renders a run
// Menus: stick or d-pad to move, trigger or Cross to choose, Circle to go back, Options pauses in a song.
// DualSense in a song: Circle toggles the autoplay bot, Square cycles the controller axis the blade lies along.
// R3 or a stick click recentres.
// ARCH (how this file works; AGENTS.md has the repo map):
//   one translation unit holds the app: globals (state), screen builders (build*) that fill `panel` rows, input (readNav),
//   song load/play (loadSongEntry/playSong/startSong/finishRun), drawing (drawFlat TV/desktop, drawEyes headset) and main().
//   screens: Title -> Select -> Playing -> Results, plus Options, Help. refreshPanel() rebuilds `panel` for the current screen
//   every frame; render::draw shows it (1.6 m ahead). in song, `session` (game::Session) judges cuts; `bot` plays on desktop.
// LOOP (main): poll -> vr::begin(f) -> read hands (vr::hand) -> sabers[] (scene space) -> readNav -> per-screen logic ->
//   if frame: drawEyes + glFinish + vr_eyes::fill + vr::submit -> on console vr::waitSlot + continue (NO flat present in VR) ->
//   else drawFlat + platform::swap. song time = playPos/48000 advanced by the audio thread (fill): audio clock drives everything.
// THREADS: audio thread runs fill(): reads `track` under try_lock(trackLock), voices under try_lock(voiceLock); never blocks.
//   main thread owns everything else. swapping `track` happens under trackLock.
// STORAGE: console "/download0/" (persistent, writable), desktop "build/": settings.txt (palette swap bg), seeds.txt (id seed),
//   scores.txt, blade-axis.txt, cache/ (maps). songs: dirs list in main(); /app0/assets/songs is the shipped location.
// MEMORY (console, fixed heap, 1 GiB requested via ps5_opengl_heap_size): loadSongEntry frees the previous song BEFORE decoding.
// !: in VR never call drawFlat/swap (flat bloom path crashed on console). loading screens go through drawEyes (see playSong).
// !: log lines containing "error"/"failed"/"no such" raise console pop-ups; avoid those words in routine logs.
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <dirent.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "bot.h"
#include "repeat.h"
#include "game.h"
#include "gl.h"
#include "library.h"
#include "mapper.h"
#include "mp3.h"
#include "platform.h"
#include "render.h"
#include "scores.h"
#include "tags.h"
#include "vmath.h"
#include "vr.h"
#include "vr_eyes.h"

#ifdef PLATFORM_PS5
#define STORAGE "/download0/"
#define ASSETS "/app0/assets/"
#else
#define STORAGE "build/"
#define ASSETS "build/"
#endif

namespace {

// ---- the song ----
// the decoded song: interleaved int16 stereo at audio::kRate. read by the audio thread, replaced by loadSongEntry.
audio::Track track;
#ifdef PLATFORM_PS5
// The runtime's app heap defaults to 128 MiB; it falls back to smaller sizes if the console cannot map this much.
extern "C" const size_t ps5_opengl_heap_size = 1024u * 1024u * 1024u;
extern "C" size_t ps5_opengl_heap_live_bytes(void);
#endif
std::mutex trackLock;  // held while the track is swapped for another song
// next sample frame the audio thread will play (starts at -kLeadIn*kRate: silence lead-in). song time = playPos/kRate.
std::atomic<long> playPos{0};
// audio thread outputs sound only while true (false in menus, pause, results).
std::atomic<bool> playing{true};
std::mutex voiceLock;
// a hit click: starts at sample `start`, sine at `freq` Hz with decay; pitch differs per hand.
struct Voice {
  long start;
  float freq;
};
std::vector<Voice> voices;

// audio callback (audio thread): song samples + any live hit clicks into `out` (interleaved stereo float). advances playPos.
// !: must not block or allocate heavily: uses try_lock and skips a block rather than waiting.
bool muted = false;  // the self-test makes no sound
void fill(float *out, int frames) {
  std::memset(out, 0, sizeof(float) * 2 * frames);
  if (!playing) return;
  std::unique_lock<std::mutex> tl(trackLock, std::try_to_lock);
  if (!tl.owns_lock()) return;
  const long pos = playPos;
  const size_t n = track.frames();
  for (int i = 0; i < frames; i++) {
    const long p = pos + i;
    if (p >= 0 && (size_t)p < n) out[2 * i] = track.pcm[2 * p] / 32768.0f * 0.8f, out[2 * i + 1] = track.pcm[2 * p + 1] / 32768.0f * 0.8f;
  }
  std::unique_lock<std::mutex> lock(voiceLock, std::try_to_lock);
  if (lock.owns_lock()) {
    for (size_t v = 0; v < voices.size();) {
      const Voice &c = voices[v];
      bool alive = false;
      for (int i = 0; i < frames; i++) {
        const long age = pos + i - c.start;
        if (age < 0 || age > 700) {
          alive = alive || age < 0;
          continue;
        }
        alive = true;
        const float s = 0.22f * std::sin(6.2831853f * c.freq * age / audio::kRate) * std::exp(-age / 140.0f);
        out[2 * i] += s, out[2 * i + 1] += s;
      }
      if (!alive) voices.erase(voices.begin() + v);
      else v++;
    }
  }
  if (muted) std::memset(out, 0, sizeof(float) * 2 * frames);
  playPos = pos + frames;
}

// queue a hit click at song time `now` (main thread); drops the oldest if > 64 are pending.
void click(double now, int colour) {
  std::lock_guard<std::mutex> lock(voiceLock);
  voices.push_back({(long)(now * audio::kRate), colour == 2 ? 3200.0f : colour == 1 ? 1300.0f : 1900.0f});  // 2 = blades clinking
  if (voices.size() > 64) voices.erase(voices.begin());
}

// ---- state ----
// which screen is active; drives refreshPanel() and the input switch in main().
enum class Screen { Title, Select, Options, Visuals, Help, Playing, Results };
Screen screen = Screen::Title;
mapper::Song song;
bool songLoaded = false;
int diff = 1;
std::unique_ptr<game::Session> session;
std::unique_ptr<game::Bot> bot;
game::ClashDetector clash;
std::vector<render::Fx> effects;
std::vector<render::TrailPoint> trails[2];  // where each saber has just been (pushTrails)
game::SaberPose sabers[2] = {{{-0.25f, 1.0f, -0.35f}, {-0.25f, 1.0f, -1.35f}}, {{0.25f, 1.0f, -0.35f}, {0.25f, 1.0f, -1.35f}}};
bool autoplay = false, paused = false, quitRequested = false;
bool demoRun = false;   // title DEMO: a random song and level on the autoplay bot; any button stops it and returns to the title. no score is kept
bool restAutoplay = false;  // what autoplay is outside a demo (the bot on a desktop with no headset or mouse)
std::string titleNote;
int demoDiffBefore = 1; // the level the song list had selected, restored when the demo ends
std::vector<library::Entry> songs;
std::string songId, songTitle, statusLine;
int titleSel = 0, songSel = 0, pauseSel = 0, resultSel = 0, optionSel = 0, visualSel = 0, helpPage = 0;
std::string optionNote;
bool userCentred = false;
int paletteId = 0;
bool paletteSwap = false;
int blockModel = 0;  // Options BLOCKS: render::blocksName
int saberModel = 0;  // Options SABERS: render::sabersName
int fxLevel = 8;     // Options EFFECTS: 0..10, render::setEffects
bool sparks = true;   // Options SPARKS: those a good cut throws; off leaves its slash of light
bool hotCuts = true;  // Options CUTS: HOT SLICE (two solid halves, glowing edge) or SIMPLE (small shards, cheaper)
bool seated = false;       // Options SEATED: the field sits lower and tighter (game::configFor) for a chair or wheelchair
bool showHints = true;     // Options HINTS: button reminders under the menus and at the start of a song
bool plainSabers = false;  // Options SABER GLOW off: bare blades, only the bloom lights them
int playArea = 0;  // 0 standard, 1 compact, 2 small: game::configFor; for shorter players, children, seated play, tight spaces
// named by the width of the block field (4 lanes: 2.0 / 1.7 / 1.4 m, game::configFor) so the order is obvious
const char *kAreaNames[3] = {"NORMAL 2.0 M", "MEDIUM 1.7 M", "SMALL 1.4 M"};
int playHands = 0;  // 0 both hands, 1 left hand only, 2 right hand only (one-handed play: its own maps and scores)
const char *kHandsNames[3] = {"BOTH", "LEFT ONLY", "RIGHT ONLY"};
#ifdef PLATFORM_PS5
int bgMode = 0;  // off until tried on the headset
#else
int bgMode = 1;
#endif
#ifdef PLATFORM_PS5
bool stageFx = false;  // Options STAGE: catwalk, reflections, lasers. off until its frame time is measured on the headset
#else
bool stageFx = true;
#endif
const char *kBgNames[3] = {"OFF", "FLAT", "3D"};
std::map<std::string, int> seeds;  // the pattern a song is played with, by song id; 1 unless re-rolled
library::Info info;
bool haveInfo = false;
std::string infoKey, artFor;
struct Result {
  long score = 0;
  float accuracy = 0, rating = 0;
  int combo = 0, hits = 0, misses = 0;
  bool best = false;
} result;
render::Panel panel;
float senseX = 0, senseY = 0;
uint32_t sense = 0;  // the Sense controllers' buttons this frame, both hands
int bladeAxis;
constexpr double kLeadIn = 3.0;
const char *kDiffNames[4] = {"easy", "medium", "hard", "extreme"};
const char *kDiffLabels[4] = {"EASY", "MEDIUM", "HARD", "EXTREME"};
const float kAxes[6][3] = {{0, 0, -1}, {0, 0, 1}, {0, 1, 0}, {0, -1, 0}, {1, 0, 0}, {-1, 0, 0}};
const char *kAxisNames[6] = {"-z", "+z", "+y", "-y", "+x", "-x"};

// pattern seed for a song (1 unless rerolled with Triangle); selects which cached map file is used.
int seedOf(const std::string &id) {
  const auto it = seeds.find(id);
  return it == seeds.end() ? 1 : it->second;
}

// The key a song's scores are filed under: another pattern of the same song is its own table.
// scores.txt key: the song id for seed 1, 'id~seed' otherwise, plus '^L' or '^R' for one-handed play (its own table).
std::string scoreKey(const std::string &id) {
  const int sd = seedOf(id);
  std::string key = sd == 1 ? id : id + "~" + std::to_string(sd);
  if (playHands) key += playHands == 1 ? "^L" : "^R";
  return key;
}

// reads settings.txt (palette, swap hands, background mode, play area, hands) and seeds.txt; applies the palette. missing files = defaults.
void loadSettings() {
  if (FILE *f = std::fopen(STORAGE "settings.txt", "r")) {
    int p = 0, sw = 0, bg = bgMode, area = playArea, hands = playHands, plain = 0, hints = 1, seat = 0, stage = stageFx ? 1 : 0, model = 0, saber = 0, hot = 1, fx = fxLevel, spark = 1;
    const int got = std::fscanf(f, "%d %d %d %d %d %d %d %d %d %d %d %d %d %d", &p, &sw, &bg, &area, &hands, &plain, &hints, &seat, &stage, &model, &saber, &hot, &fx, &spark);
    if (got >= 2 && p >= 0 && p < render::paletteCount()) paletteId = p, paletteSwap = sw != 0;
    if (got >= 3 && bg >= 0 && bg < 3) bgMode = bg;
    if (got >= 4 && area >= 0 && area < 3) playArea = area;
    if (got >= 5 && hands >= 0 && hands < 3) playHands = hands;
    if (got >= 6) plainSabers = plain != 0;
    if (got >= 7) showHints = hints != 0;
    if (got >= 8) seated = seat != 0;
    if (got >= 9) stageFx = stage != 0;
    if (got >= 10 && model >= 0 && model < render::blocksCount()) blockModel = model;
    if (got >= 11 && saber >= 0 && saber < render::sabersCount()) saberModel = saber;
    if (got >= 12) hotCuts = hot != 0;
    if (got >= 13 && fx >= 0 && fx <= 10) fxLevel = fx;
    if (got >= 14) sparks = spark != 0;
    std::fclose(f);
  }
  if (FILE *f = std::fopen(STORAGE "seeds.txt", "r")) {
    char id[32];
    int sd;
    while (std::fscanf(f, "%31s %d", id, &sd) == 2) seeds[id] = sd;
    std::fclose(f);
  }
  render::setPalette(paletteId, paletteSwap);
  render::setBlocks(blockModel);
  render::setSabers(saberModel);
  render::setEffects(fxLevel);
}

// writes settings.txt and applies the palette to the renderer. call after any option change.
void saveSettings() {
  render::setPalette(paletteId, paletteSwap);
  render::setBlocks(blockModel);
  render::setSabers(saberModel);
  render::setEffects(fxLevel);
  if (FILE *f = std::fopen(STORAGE "settings.txt", "w")) {
    std::fprintf(f, "%d %d %d %d %d %d %d %d %d %d %d %d %d %d\n", paletteId, paletteSwap ? 1 : 0, bgMode, playArea, playHands, plainSabers ? 1 : 0, showHints ? 1 : 0, seated ? 1 : 0, stageFx ? 1 : 0, blockModel, saberModel, hotCuts ? 1 : 0, fxLevel, sparks ? 1 : 0);
    std::fclose(f);
  }
}

// writes seeds.txt (only non-default seeds).
void saveSeeds() {
  if (FILE *f = std::fopen(STORAGE "seeds.txt", "w")) {
    for (const auto &kv : seeds)
      if (kv.second != 1) std::fprintf(f, "%s %d\n", kv.first.c_str(), kv.second);
    std::fclose(f);
  }
}

// 'm:ss' for the song info line.
std::string clock(double seconds) {
  char b[16];
  std::snprintf(b, sizeof b, "%d:%02d", (int)seconds / 60, (int)seconds % 60);
  return b;
}

// truncates to n bytes with '..', backing up to a UTF-8 character boundary so Cyrillic never splits mid-glyph.
std::string clip(const std::string &s, size_t n) {
  if (s.size() <= n) return s;
  size_t k = n - 2;
  while (k > 0 && ((unsigned char)s[k] & 0xC0) == 0x80) k--;
  return s.substr(0, k) + "..";
}

// controller buzz, except in a demo (the controllers are lying on the table; the bot is the one playing).
void buzz(int side, float strength) {
  if (!autoplay) vr::haptic(side, strength);
}

float bladeLength();  // defined with the saber code below

// The headset's own rumble motor (the Sense controllers' haptics are not reachable from a title yet, see docs/SENSE-CONTROLLERS.md).
// vr::vibrate holds a level until changed, so a buzz is a level plus an end time (wall clock); main() applies it every frame.
// 0..1 of the motor's range; a clash is the strongest feedback, a bad cut a faint one.
float headLevel = 0;
double headUntil = 0;
void headBuzz(float strength, double seconds) {
  headLevel = std::max(headLevel * (platform::seconds() < headUntil ? 1.0f : 0.0f), strength);
  headUntil = platform::seconds() + seconds;
}

// records where the sabers are at song time `now`, for their trails; call once per frame in play. time going back (a restart) clears them.
void pushTrails(double now) {
  for (int c = 0; c < 2; c++) {
    auto &tr = trails[c];
    if (!tr.empty() && now < tr.back().t) tr.clear();
    if (!tr.empty() && now == tr.back().t) continue;  // the audio clock moves in steps: two frames can share a time
    tr.push_back({now, sabers[c].base, sabers[c].tip});
    size_t old = 0;
    while (old < tr.size() && now - tr[old].t > render::kTrailLife + 0.05) old++;
    tr.erase(tr.begin(), tr.begin() + old);
  }
}

// which way saber c's tip is going, over its last ~30 ms (zero when unknown).
game::Vec3 swingDir(int c) {
  const auto &tr = trails[c];
  if (tr.size() < 2) return {};
  size_t i = tr.size() - 2;
  while (i > 0 && tr.back().t - tr[i].t < 0.03) i--;
  const game::Vec3 &a = tr[i].tip, &b = tr.back().tip;
  return {b.x - a.x, b.y - a.y, b.z - a.z};
}

// the effect for a cut (Hit or BadCut): the plane through the blade and its swing is where the block comes apart.
render::Fx cutFx(const game::Event &e, double now) {
  const bool good = e.kind == game::Event::Hit;
  render::Fx f{e.pos, good ? e.color : 2, now, swingDir(e.color)};
  const mapper::Note &note = session->notes()[e.note];
  f.mark = note.dir, f.noteTime = note.time;
  const game::SaberPose &p = sabers[e.color];
  const game::Vec3 b = {p.tip.x - p.base.x, p.tip.y - p.base.y, p.tip.z - p.base.z}, &d = f.dir;
  game::Vec3 n = {d.y * b.z - d.z * b.y, d.z * b.x - d.x * b.z, d.x * b.y - d.y * b.x};
  float l = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
  if (l < 1e-4f) n = {1, 0, 0}, l = 1;  // a still or stabbing blade (Easy counts a touch): straight down the middle
  f.normal = {n.x / l, n.y / l, n.z / l};
  // where the blade went through, but never so near a side that one half is a sliver
  const float off = (p.base.x - e.pos.x) * f.normal.x + (p.base.y - e.pos.y) * f.normal.y + (p.base.z - e.pos.z) * f.normal.z, most = 0.2f * session->config().noteSize;
  f.offset = std::clamp(off, -most, most);
  return f;
}

// (re)start the loaded song at the current `diff`: new Session (touchCuts on Easy) and Bot, clear fx, rewind audio to the lead-in.
void startSong() {
  const auto &notes = song.maps[diff].notes;
  game::Config cfg = game::configFor(playArea, seated);
  cfg.touchCuts = diff == 0;
  session = std::make_unique<game::Session>(notes, cfg);
  game::BotStyle style;
  style.human = true, style.bpm = (float)(song.bpm > 0 ? song.bpm : 120), style.blade = bladeLength(), style.seed = (unsigned)diff + 1;
  bot = std::make_unique<game::Bot>(notes, cfg, 0.03f, 0.8f, 0.09f, style);
  effects.clear();
  clash = game::ClashDetector();
  playPos = (long)(-kLeadIn * audio::kRate);
  session->restart(-kLeadIn);
  paused = false;
  playing = true;
  platform::log("game: %s, %zu notes", kDiffNames[diff], notes.size());
}

// folds a Sense controller's buttons and stick into this frame's shared navigation inputs (either hand can drive menus).
void takeSense(const vr::Hand &h) {
  sense |= h.buttons;
  if (std::fabs(h.stick[0]) > std::fabs(senseX)) senseX = h.stick[0];
  if (std::fabs(h.stick[1]) > std::fabs(senseY)) senseY = h.stick[1];
}

// What the player asked for this frame, from either hand or the DualSense: moves and choices as presses.
// menu intent this frame, as edge-triggered presses (not held): move, select, back, options/pause, reroll (Triangle).
struct Nav {
  bool up = false, down = false, left = false, right = false, select = false, back = false, options = false, reroll = false;
  bool repeated = false;  // this up/down came from holding the stick (auto-repeat), not a fresh press
};

// combines DualSense and Sense inputs into Nav. stick thresholds 0.6; select = Cross or either trigger; back = Circle, Create or Square;
// pause (options) = Options or Triangle. so ONE controller alone can do everything: the left Sense has trigger, Square and Triangle, the
// right has trigger, Circle and Options. (Square no longer cycles the blade axis from a Sense controller: DualSense only.)
// edge detection uses file-static previous states: call exactly once per frame.
Nav readNav() {
  static bool pl, pr, ps, pb, po, pt;
  static AutoRepeat repeatUp, repeatDown;  // up and down repeat while held (long lists); the rest are single presses
  const platform::Pad pad = platform::pad();
  const float x = std::fabs(senseX) > std::fabs(pad.lx) ? senseX : pad.lx, y = std::fabs(senseY) > std::fabs(pad.ly) ? senseY : pad.ly;
  const uint32_t b = pad.buttons | sense;
  const bool u = (b & platform::BTN_UP) || y < -0.6f, d = (b & platform::BTN_DOWN) || y > 0.6f, l = (b & platform::BTN_LEFT) || x < -0.6f,
             r = (b & platform::BTN_RIGHT) || x > 0.6f, s = (b & (platform::BTN_CROSS | platform::BTN_L2 | platform::BTN_R2)) || pad.l2 > 0.5f || pad.r2 > 0.5f,
             k = (b & (platform::BTN_CIRCLE | platform::BTN_CREATE | platform::BTN_SQUARE)) != 0,
             o = (b & (platform::BTN_OPTIONS | platform::BTN_TRIANGLE)) != 0, t = (b & platform::BTN_TRIANGLE) != 0;
  Nav n;
  n.up = repeatUp.update(u, platform::seconds()), n.down = repeatDown.update(d, platform::seconds()), n.repeated = repeatUp.repeated || repeatDown.repeated, n.left = l && !pl, n.right = r && !pr, n.select = s && !ps, n.back = k && !pb, n.options = o && !po, n.reroll = t && !pt;
  pl = l, pr = r, ps = s, pb = k, po = o, pt = t;
  return n;
}

// Moves a menu cursor.
// wraps a menu cursor on up/down presses; auto-repeat from a held stick stops at the ends.
void step(int &sel, int count, const Nav &n) {
  if (n.up && !(n.repeated && sel == 0)) sel = (sel + count - 1) % count;                  // a press wraps; held, the list stops at its end
  if (n.down && !(n.repeated && sel == count - 1)) sel = (sel + 1) % count;
}

// which controller axis the blade lies along (kAxes): persisted in blade-axis.txt, cycled with Square. default -z.
void loadBladeAxis() {
  if (FILE *f = std::fopen(STORAGE "blade-axis.txt", "r")) {
    int a = 0;
    if (std::fscanf(f, "%d", &a) == 1 && a >= 0 && a < 6) bladeAxis = a;
    std::fclose(f);
  }
}

// persists bladeAxis.
void saveBladeAxis() {
  if (FILE *f = std::fopen(STORAGE "blade-axis.txt", "w")) {
    std::fprintf(f, "%d\n", bladeAxis);
    std::fclose(f);
  }
}

// ---- tracker space to the scene: about the recentre point, level, the head's rest height at 1.6 m ----
// tracker space -> scene space: subtract the recentre origin, undo its yaw, then lift so the rest head height is 1.6 m.
void toScene(const float p[3], float out[3]) {
  float op[3], yaw[4];
  vr::origin(op, yaw);
  const float inv[4] = {0, -yaw[1], 0, yaw[3]};
  const float t[3] = {p[0] - op[0], p[1] - op[1], p[2] - op[2]};
  rotate(inv, t, out);
  out[1] += 1.6f;
}

// orientation quaternion tracker space -> scene space (undo the recentre yaw only; scene stays level).
void quatToScene(const float q[4], float out[4]) {
  float op[3], yaw[4];
  vr::origin(op, yaw);
  const float inv[4] = {0, -yaw[1], 0, yaw[3]};
  qmul(inv, q, out);
}

// The saber a controller makes: the hilt at the controller, the blade along its chosen axis.
// hilt at the controller, tip = hilt + bladeLength() m along the chosen axis rotated by the controller orientation. scene space.
// blade length by level: the easier the level the longer the blade (more reach), 1.3 / 1.2 / 1.1 / 1.0 m for Easy..Extreme.
float bladeLength() {
  static const float len[4] = {1.3f, 1.2f, 1.1f, 1.0f};
  return len[diff];
}

game::SaberPose saberFrom(const vr::Hand &h) {
  float pos[3], q[4];
  toScene(h.pos, pos);
  quatToScene(h.quat, q);
  float d[3];
  rotate(q, kAxes[bladeAxis], d);
  const float len = bladeLength(), top[3] = {0, bladeAxis == 2 || bladeAxis == 3 ? 0.0f : 1.0f, bladeAxis == 2 || bladeAxis == 3 ? 1.0f : 0.0f};
  float u[3];  // any controller axis across the blade: the drawn hilt turns with the wrist
  rotate(q, top, u);
  return {{pos[0], pos[1], pos[2]}, {pos[0] + d[0] * len, pos[1] + d[1] * len, pos[2] + d[2] * len}, {u[0], u[1], u[2]}};
}


// ---- the screens ----
// build* functions: fill `panel` rows {text,size,style} for a screen; selection shown by a '> ' prefix and style 2.
void buildTitle() {
  panel.rows.clear();
  panel.add("PULSE", 0.05f, 0);
  panel.add("RHYTHM SABERS", 0.014f, 3);
  panel.add(" ", 0.02f);
  const char *items[5] = {"PLAY", "DEMO", "HOW TO PLAY", "OPTIONS", "QUIT"};
  for (int i = 0; i < 5; i++) panel.add(std::string(i == titleSel ? "> " : "  ") + items[i], 0.022f, i == titleSel ? 2 : 1);
  if (!titleNote.empty()) panel.add(titleNote, 0.012f, 5);
  if (showHints) {
    panel.add(" ", 0.012f);
    panel.add("UP DOWN CHOOSE   TRIGGER SELECT   R3 CENTRES THE VIEW", 0.009f, 3);
  }
}

constexpr int kHelpPages = 2;

// two-page rules/scoring/controls text. keep it in sync with core/game.cpp rules and scores.cpp ranks.
void buildHelp() {
  panel.rows.clear();
  panel.add(helpPage == 0 ? "HOW TO PLAY" : "SCORING AND CONTROLS", 0.026f, 0);
  panel.add(" ", 0.008f);
  auto head = [](const char *t) { panel.add(t, 0.015f, 4); };
  auto line = [](const char *t) { panel.add(t, 0.0115f, 1); };
  if (helpPage == 0) {
    panel.add("CUT EACH BLOCK WITH THE SABER OF ITS COLOUR", 0.0115f, 3);
    panel.add(" ", 0.006f);
    head("EASY: DOTS");
    line("CUT A DOT IN ANY DIRECTION, OR JUST TOUCH IT");
    head("MEDIUM: LINES");
    line("A LINE SHOWS THE WAY TO CUT, NOT WHICH END:");
    line("CUT ALONG IT, UP OR DOWN, LEFT OR RIGHT, FOR");
    line("FULL POINTS, OR ACROSS IT FOR HALF POINTS.");
    line("HIT IT AND YOUR COMBO STAYS.");
    head("HARD: ARROWS");
    line("CUT THE WAY THE ARROW POINTS. THE WRONG WAY");
    line("SCORES NOTHING AND BREAKS YOUR COMBO.");
    head("EXTREME");
    line("HARD WITH MORE BLOCKS, PAIRS AND FASTER RUNS");
  } else {
    line("A GOOD CUT SCORES UP TO 115 TIMES YOUR MULTIPLIER");
    line("FAST, WIDE SWINGS AND CUTTING THE MIDDLE SCORE MORE");
    line("MULTIPLIER: X2 AT 2 IN A ROW, X4 AT 6, X8 AT 14");
    line("A MISS OR A BAD CUT RESETS IT");
    line("RANK, S TO F: HALF FROM BLOCKS HIT, HALF FROM SCORE");
    panel.add(" ", 0.008f);
    head("CONTROLS");
    line("R3 CENTRES THE MENU. PAUSE: OPTIONS OR TRIANGLE");
    line("BACK: CIRCLE OR SQUARE. EITHER CONTROLLER WORKS ALONE");
    line("SABER LENGTH: EASY 1.3 M, MEDIUM 1.2, HARD 1.1, EXTREME 1.0");
    line("TRIANGLE ON SONG SELECT PICKS A NEW PATTERN");
    line("OPTIONS, VISUALS: COLOUR-BLIND SETS, LOOKS, EFFECTS");
    line("PLAY AREA: A SMALLER, EASIER FIELD (WIDTH IN METRES)");
    line("HANDS: LEFT OR RIGHT ONLY. SEATED: A LOWER FIELD");
    line("THE PS5 STILL NEEDS BOTH CONTROLLERS ON: PUT");
    line("THE SPARE DOWN AND PULSE PLAYS WITH ONE");
  }
  panel.add(" ", 0.008f);
  panel.add(std::string("LEFT RIGHT PAGE ") + std::to_string(helpPage + 1) + "/" + std::to_string(kHelpPages) + "     BACK TO RETURN", 0.009f, 3);
}

// the settings, by name. two pages: how it plays (Options) and how it looks (Visuals). a page is a list of these, in the order shown.
// new setting: a name here, a place in a page, its text and help below, its action in main()'s Options case, settings.txt.
enum class Opt { Visuals, SwapHands, PlayArea, Hands, Seated, Hints, Rescan, Colours, Blocks, Sabers, SaberGlow, Cuts, Sparks, Background, Stage, Effects, Back };
const std::vector<Opt> kOptionsPage = {Opt::Visuals, Opt::PlayArea, Opt::Hands, Opt::SwapHands, Opt::Seated, Opt::Hints, Opt::Rescan, Opt::Back};
const std::vector<Opt> kVisualsPage = {Opt::Blocks, Opt::Sabers, Opt::SaberGlow, Opt::Cuts, Opt::Sparks, Opt::Colours, Opt::Background, Opt::Stage, Opt::Effects, Opt::Back};

// a setting's row: name and present value.
std::string optionText(Opt o) {
  auto choice = [](const char *name, const std::string &value) { return std::string(name) + "   < " + value + " >"; };
  auto onOff = [](const char *name, bool on) { return std::string(name) + (on ? "   ON" : "   OFF"); };
  switch (o) {
    case Opt::Visuals: return "VISUALS";
    case Opt::SwapHands: return onOff("SWAP HANDS", paletteSwap);
    case Opt::PlayArea: return choice("PLAY AREA", kAreaNames[playArea]);
    case Opt::Hands: return choice("HANDS", kHandsNames[playHands]);
    case Opt::Seated: return onOff("SEATED", seated);
    case Opt::Hints: return onOff("HINTS", showHints);
    case Opt::Rescan: return "RESCAN MUSIC";
    case Opt::Colours: return choice("COLOURS", render::paletteName(paletteId));
    case Opt::Blocks: return choice("BLOCKS", render::blocksName(blockModel));
    case Opt::Sabers: return choice("SABERS", render::sabersName(saberModel));
    case Opt::SaberGlow: return onOff("SABER GLOW", !plainSabers);
    case Opt::Cuts: return choice("CUTS", hotCuts ? "HOT SLICE" : "SIMPLE");
    case Opt::Sparks: return onOff("SPARKS", sparks);
    case Opt::Background: return choice("BACKGROUND", kBgNames[bgMode]);
    case Opt::Stage: return onOff("STAGE", stageFx);
    case Opt::Effects: return choice("EFFECTS", std::string(fxLevel, '#') + std::string(10 - fxLevel, '-') + " " + std::to_string(fxLevel));
    case Opt::Back: return "BACK";
  }
  return "";
}

// the line of help under the page for the selected row.
const char *optionHelp(Opt o) {
  switch (o) {
    case Opt::Visuals: return "BLOCKS, SABERS, COLOURS, BACKGROUND AND THE LIGHT SHOW";
    case Opt::SwapHands: return "LEFT HAND BLOCK ON THE LEFT, RIGHT HAND ON THE RIGHT";
    case Opt::PlayArea: return "A SMALLER FIELD BRINGS THE BLOCKS CLOSER AND IS EASIER: CHILDREN, SEATED PLAY";
    case Opt::Hands: return "ONE HAND ONLY: EVERY BLOCK IS FOR THAT HAND AND THE PATTERNS ARE SPACED FOR IT";
    case Opt::Seated: return "FOR A CHAIR OR WHEELCHAIR: THE BLOCKS COME LOWER, NO HIGH REACH";
    case Opt::Hints: return "BUTTON REMINDERS UNDER THE MENUS AND AS A SONG STARTS";
    case Opt::Rescan: return "LOOK FOR NEW SONGS";
    case Opt::Colours: return "COLOUR-BLIND AND HIGH CONTRAST SETS";
    case Opt::Blocks: return "THE SHAPE OF THE BLOCKS. MIXED CHANGES IT WITH THE PARTS OF THE SONG";
    case Opt::Sabers: return "THE LOOK OF THE SABERS ONLY: THEY ALL REACH EQUALLY FAR";
    case Opt::SaberGlow: return "OFF: BARE BLADES WITH NO LIGHT AROUND THEM AND NO TRAILS";
    case Opt::Cuts: return "HOT SLICE: TWO GLOWING HALVES. SIMPLE IF THE PICTURE STUTTERS";
    case Opt::Sparks: return "SPARKS OFF A GOOD CUT. OFF IF CUTS MAKE THE PICTURE STUTTER";
    case Opt::Background: return "RINGS AND FRACTALS THAT FOLLOW THE MUSIC";
    case Opt::Stage: return "A CATWALK THAT MIRRORS THE BLOCKS, AND LASERS ON THE BEAT";
    case Opt::Effects:
      if (!bgMode) return "TURN BACKGROUND ON TOO, FOR THE RINGS AND FRACTALS";
      if (!stageFx) return "TURN STAGE ON TOO, FOR THE LASERS";
      return "0: NO FRACTALS OR LASERS.  8: STANDARD.  10: FULL LIGHT SHOW";
    case Opt::Back: return " ";
  }
  return " ";
}

// either settings page, with sample blocks and sabers beside it. optionNote (the rescan result) takes the place of the help until the cursor moves.
void buildOptions(const char *title, const std::vector<Opt> &page, int sel) {
  panel.rows.clear();
  panel.preview = true;
  panel.add(title, 0.03f, 0);
  panel.add(" ", 0.012f);
  for (int i = 0; i < (int)page.size(); i++) panel.add((i == sel ? "> " : "  ") + optionText(page[i]), 0.019f, i == sel ? 2 : 1);
  panel.add(" ", 0.012f);
  if (optionNote.empty()) panel.add(optionHelp(page[sel]), 0.0085f, 3);
  else panel.add(optionNote, 0.012f, 4);
}

// song list (+-2 around the selection), cover art, difficulty, BPM/length (if analysed), pattern, best score.
void buildSelect() {
  panel.rows.clear();
  panel.add("SELECT SONG", 0.026f, 0);
  if (songs.empty()) {
    panel.add(" ", 0.012f);
    panel.add("NO SONGS FOUND", 0.018f, 5);
    panel.add("COPY MP3 FILES TO THE APP'S assets/songs FOLDER", 0.011f, 3);
    panel.add("THEN OPTIONS, RESCAN MUSIC", 0.011f, 3);
    return;
  }
  const int n = (int)songs.size();
  if (artFor != songs[songSel].id) {
    artFor = songs[songSel].id;
    std::vector<uint8_t> rgb;
    if (tags::cover(songs[songSel].path.c_str(), rgb)) render::setArt(rgb.data());
    else render::setArt(nullptr);
  }
  panel.addArt(0.8f);
  for (int k = -2; k <= 2; k++) {
    const int i = songSel + k;
    if (i < 0 || i >= n) {
      panel.add(" ", 0.014f);
      continue;
    }
    panel.add((k == 0 ? "> " : "  ") + clip(songs[i].title, 40), k == 0 ? 0.02f : 0.014f, k == 0 ? 2 : std::abs(k) == 2 ? 3 : 1);
  }
  panel.add(" ", 0.012f);
  panel.add(std::string(diff > 0 ? "< " : "  ") + kDiffLabels[diff] + (diff < 3 ? " >" : "  "), 0.022f, 4);
  const library::Entry &cur = songs[songSel];
  const int sd = seedOf(cur.id);
  if (infoKey != cur.id + std::to_string(sd) + "h" + std::to_string(playHands)) {
    infoKey = cur.id + std::to_string(sd) + "h" + std::to_string(playHands);
    haveInfo = library::cachedInfo(cur, STORAGE "cache", sd, playHands, info);
  }
  char line[96];
  if (haveInfo) {
    std::snprintf(line, sizeof line, "%.0f BPM   %s   %d NOTES   %.1f PER SECOND", info.bpm, clock(info.duration).c_str(), info.notes[diff], info.duration > 0 ? info.notes[diff] / info.duration : 0.0);
    panel.add(line, 0.012f, 1);
  } else {
    panel.add("BPM AND LENGTH SHOWN ONCE ANALYSED", 0.012f, 3);
  }
  std::snprintf(line, sizeof line, "PATTERN %d", sd);
  panel.add(line, 0.011f, 3);
  const scores::Best b = scores::get(scoreKey(cur.id), diff);
  if (b.plays) std::snprintf(line, sizeof line, "BEST %ld   %s   %.1f%%   COMBO %d", b.score, scores::rank(b.rating), (double)b.accuracy, b.combo);
  else std::snprintf(line, sizeof line, "NO SCORE YET");
  panel.add(line, 0.014f, 1);
  if (!statusLine.empty()) panel.add(statusLine, 0.012f, 5);
  panel.add(" ", 0.01f);
  if (showHints) {
    panel.add("UP DOWN SONG   LEFT RIGHT LEVEL", 0.009f, 3);
    panel.add("TRIANGLE NEW PATTERN   TRIGGER PLAY", 0.009f, 3);
    panel.add("CIRCLE (OR LEFT SQUARE): BACK TO THE MENU AND OPTIONS", 0.009f, 3);
  }
}

// pause menu rows.
void buildPause() {
  panel.rows.clear();
  panel.add("PAUSED", 0.03f, 0);
  const std::string items[4] = {"RESUME", "RESTART", "SONG SELECT", "QUIT"};
  for (int i = 0; i < 4; i++) panel.add(std::string(i == pauseSel ? "> " : "  ") + items[i], 0.018f, i == pauseSel ? 2 : 1);
  if (showHints) {
    panel.add(" ", 0.01f);
    panel.add("CIRCLE RESUMES   R3 CENTRES THE VIEW", 0.009f, 3);
  }
}

// rank (from rating), score, accuracy, hits/misses, new-best marker, then replay / new pattern / song select.
void buildResults() {
  panel.rows.clear();
  panel.add("SONG COMPLETE", 0.03f, 0);
  panel.add(clip(songTitle, 38) + "   " + kDiffNames[diff], 0.012f, 3);
  panel.add(" ", 0.012f);
  panel.add(scores::rank(result.rating), 0.07f, result.rating >= 70 ? 4 : result.rating >= 50 ? 0 : 5);
  char line[96];
  std::snprintf(line, sizeof line, "SCORE %ld", result.score);
  panel.add(line, 0.022f, 2);
  std::snprintf(line, sizeof line, "ACCURACY %.1f%%   MAX COMBO %d", (double)result.accuracy, result.combo);
  panel.add(line, 0.014f, 1);
  std::snprintf(line, sizeof line, "HIT %d   MISSED %d", result.hits, result.misses);
  panel.add(line, 0.014f, 1);
  if (result.best) panel.add("NEW BEST", 0.02f, 4);
  panel.add(" ", 0.012f);
  const char *items[3] = {"PLAY AGAIN", "NEW PATTERN", "SONG SELECT"};
  for (int i = 0; i < 3; i++) panel.add(std::string(i == resultSel ? "> " : "  ") + items[i], 0.018f, i == resultSel ? 2 : 1);
}

// load+analyse a song into the globals. frees the previous song's memory first (finite console heap), then library::load.
// false if it cannot be read. blocking (seconds): callers draw a loading frame first (playSong).
bool loadSongEntry(const library::Entry &e) {
  // The console's heap is 256 MiB and fixed: let go of the last song before decoding the next.
  playing = false;
  session.reset();
  bot.reset();
  effects.clear();
  songLoaded = false;
  {
    std::lock_guard<std::mutex> lock(trackLock);
    std::vector<int16_t>().swap(track.pcm);
  }
  song = mapper::Song();
  platform::log("library: loading %s", clip(e.title, 60).c_str());
  audio::Track t;
  mapper::Song s;
  if (!library::load(e, STORAGE "cache", seedOf(e.id), playHands, t, s)) return false;
#ifdef PLATFORM_PS5
  platform::log("game: heap in use %zu MiB", ps5_opengl_heap_live_bytes() >> 20);
#endif
  playing = false;
  {
    std::lock_guard<std::mutex> lock(trackLock);
    track = std::move(t);
  }
  song = std::move(s);
  songLoaded = true;
  songId = scoreKey(e.id), songTitle = e.title;
  return true;
}

bool havePanel = false;
void drawFlat(double now);
void drawEyes(const vr::Frame &f, double now);
bool vrActive = false;

// shows a LOADING panel (through drawEyes in VR, drawFlat on desktop), loads, then starts the song. false => statusLine set.
bool playSong(const library::Entry &e) {
  panel.rows.clear();
  panel.add("LOADING", 0.026f, 0);
  panel.add(clip(e.title, 38), 0.014f, 1);
  panel.add("ANALYSING THE SONG, A MOMENT", 0.01f, 3);
  havePanel = true;
  if (vrActive) {
    vr::Frame f;
    if (vr::begin(f)) {
      drawEyes(f, platform::seconds());
      glFinish();
      vr_eyes::fill(f.buffer);
      vr::submit();
    }
  } else {
    drawFlat(0);
    platform::swap();
  }
  if (!loadSongEntry(e)) return false;
  vr::recenter();  // the play area centres on where the player stands as the song starts
  userCentred = true;
  screen = Screen::Playing;
  if (demoRun) autoplay = true;
  startSong();
  return true;
}

// end of song: compute accuracy and rating, record the score, switch to Results.
void finishRun() {
  const game::Stats &st = session->stats();
  result.score = st.score, result.combo = st.maxCombo, result.hits = st.hits, result.misses = st.misses + st.badCuts;
  result.accuracy = session->maxScore() ? (float)(100.0 * st.score / session->maxScore()) : 0.0f;
  result.rating = scores::rating(result.accuracy, st.hits, (int)session->notes().size());
  result.best = !autoplay && scores::record(songId, diff, result.score, result.accuracy, result.rating, result.combo);  // a demo run keeps no score
  playing = false;
  resultSel = 0;
  screen = Screen::Results;
  platform::log("game: finished %s %s: %ld, %.1f%%, rank %s%s%s", songTitle.c_str(), kDiffNames[diff], result.score, (double)result.accuracy, scores::rank(result.rating),
                result.best ? " (new best)" : "", autoplay ? " (demo, not recorded)" : "");
}

// title DEMO: a random song at a random level plays itself. false => nothing to play (titleNote says why).
void startDemo() {
  if (songs.empty()) {
    titleNote = "NO SONGS FOUND";
    return;
  }
  static uint32_t rng = 0;
  rng = rng * 1664525u + 1013904223u + (uint32_t)(platform::seconds() * 1e6);
  const size_t pick = (rng >> 8) % songs.size();
  demoDiffBefore = diff;
  diff = (int)((rng >> 4) & 3);
  demoRun = true;
  platform::log("game: demo %s %s", songs[pick].id.c_str(), kDiffNames[diff]);
  if (!playSong(songs[pick])) {
    demoRun = false, diff = demoDiffBefore, autoplay = restAutoplay;
    titleNote = "COULD NOT READ THAT SONG";
  }
}

// leaves the demo (a button, or the song ending) for the title; restores the level the song list had.
void stopDemo() {
  demoRun = false, paused = false, playing = false;
  autoplay = restAutoplay;
  diff = demoDiffBefore;
  screen = Screen::Title;
  effects.clear();
  platform::log("game: demo ended");
}

// ---- drawing ----
void refreshPanel() {
  havePanel = true;
  panel.preview = false;
  switch (screen) {
    case Screen::Title: buildTitle(); break;
    case Screen::Select: buildSelect(); break;
    case Screen::Options: buildOptions("OPTIONS", kOptionsPage, optionSel); break;
    case Screen::Visuals: buildOptions("VISUALS", kVisualsPage, visualSel); break;
    case Screen::Help: buildHelp(); break;
    case Screen::Results: buildResults(); break;
    case Screen::Playing:
      havePanel = paused;
      if (paused) buildPause();
      break;
  }
}

// snapshot of what render needs this frame: song time, session, song, notes speed, sabers, fx, panel (if havePanel).
render::Scene sceneAt(double now) {
  render::Scene s;
  const bool inSong = screen == Screen::Playing || screen == Screen::Results;
  s.now = now, s.diff = diff, s.plainSabers = plainSabers, s.sabers = sabers, s.effects = &effects, s.clock = platform::seconds();
  if (inSong && songLoaded) s.song = &song, s.downbeatPhase = song.downbeatPhase;
  if (screen == Screen::Playing) s.session = session.get();
  s.trails = trails, s.stage = stageFx, s.hotCuts = hotCuts, s.sparks = sparks;
  s.panel = havePanel ? &panel : nullptr;
  return s;
}

// the flat view (desktop window, TV in flat mode): draws through the bloom target with a camera placed from the panel size.
// !: never call in VR on the console (see file header).
void drawFlat(double now) {
  render::Scene sc = sceneAt(now);
  sc.maxZ = 1e9f;
  sc.bg = bgMode ? 2 : 0, sc.bg3d = bgMode == 2, sc.hdr = true;
  // A menu fills the window: move in on it and leave the sabers out of the way of the text.
  if (havePanel) sc.sabers = nullptr;
  float bg[3];
  render::background(sc, bg);
  const int w = platform::width(), h = platform::height();
  render::postBegin(w, h);
  glClearColor(bg[0], bg[1], bg[2], 1);
  glEnable(GL_DEPTH_TEST);
  glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
  const float a = (float)w / h, tan[4] = {0.7f * a, 0.7f * a, 0.7f, 0.7f};
  float ez = 1.9f;
  if (havePanel) {
    float pw, ph;
    render::panelSize(panel, pw, ph);
    ez = -1.6f + std::max(pw * 0.46f, ph * 0.82f);
  }
  const float eye[3] = {0, havePanel ? 1.5f : 1.7f, ez}, q[4] = {0, 0, 0, 1};
  render::draw(frustum(tan, 0.05f, 120.0f) * eyeView(eye, q), sc, bg);
  render::postEnd();
}

// the headset view: clear the side-by-side eye framebuffer, then render each eye in its half with its own frustum/pose from `f`;
// also draws the head-locked R3 hint until the user recentres. background mode: no bloom here (cost).
void drawEyes(const vr::Frame &f, double now) {
  const int eye = vr_eyes::eye();
  render::Scene sc = sceneAt(now);
  sc.bg = bgMode ? 1 : 0, sc.bg3d = bgMode == 2;
  float bg[3];
  render::background(sc, bg);
  glBindFramebuffer(GL_FRAMEBUFFER, vr_eyes::framebuffer());
  glEnable(GL_DEPTH_TEST);
  glViewport(0, 0, eye * 2, eye);
  glClearColor(bg[0], bg[1], bg[2], 1);
  glClearDepth(1);
  glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
  for (int e = 0; e < 2; e++) {
    float p[3], q[4];
    toScene(f.eye[e].pos, p);
    quatToScene(f.eye[e].quat, q);
    glViewport(e * eye, 0, eye, eye);
    // ! the console's GL does not cut at the viewport's edge: without this, whatever crosses the edge of one eye's view goes on into the other
    // eye's half (ps5-opengl 1.0.4: a guard band of 16k pixels and the framebuffer's own size as scissor).
    glEnable(GL_SCISSOR_TEST), glScissor(e * eye, 0, eye, eye);
    // Cull against where THIS eye really is: a player who steps or leans toward the field (small play areas bring the blocks closer)
    // would otherwise have blocks and shards cross the eye plane, where GL does not clip and the triangles vanish.
    sc.maxZ = p[2] - 0.3f;
    render::draw(frustum(f.eye[e].tan, 0.05f, 150.0f) * eyeView(p, q), sc, bg);
    static const double started = platform::seconds();
    if (screen == Screen::Playing && autoplay && now < 5 && !paused) {
      float p0[3], p1[3], hq[4];
      toScene(f.eye[0].pos, p0);
      toScene(f.eye[1].pos, p1);
      quatToScene(f.eye[0].quat, hq);
      const float mid[3] = {(p0[0] + p1[0]) / 2, (p0[1] + p1[1]) / 2, (p0[2] + p1[2]) / 2};
      render::hint(frustum(f.eye[e].tan, 0.05f, 150.0f) * eyeView(p, q), mid, hq, "DEMO: SIT BACK AND WATCH", "PRESS ANY BUTTON TO STOP");
    } else if (showHints && screen == Screen::Playing && !autoplay && now < 5 && !paused) {
      float p0[3], p1[3], hq[4];
      toScene(f.eye[0].pos, p0);
      toScene(f.eye[1].pos, p1);
      quatToScene(f.eye[0].quat, hq);
      const float mid[3] = {(p0[0] + p1[0]) / 2, (p0[1] + p1[1]) / 2, (p0[2] + p1[2]) / 2};
      render::hint(frustum(f.eye[e].tan, 0.05f, 150.0f) * eyeView(p, q), mid, hq, "TRIANGLE OR OPTIONS: PAUSE MENU", "R3: CENTRE THE VIEW");
    }
    if (!userCentred && screen != Screen::Playing && platform::seconds() - started < 40) {
      float p0[3], p1[3], hq[4];
      toScene(f.eye[0].pos, p0);
      toScene(f.eye[1].pos, p1);
      quatToScene(f.eye[0].quat, hq);
      const float mid[3] = {(p0[0] + p1[0]) / 2, (p0[1] + p1[1]) / 2, (p0[2] + p1[2]) / 2};
      render::hint(frustum(f.eye[e].tan, 0.05f, 150.0f) * eyeView(p, q), mid, hq, "PRESS R3 TO CENTRE THE MENU", "LOOK STRAIGHT AHEAD FIRST");
    }
  }
  glDisable(GL_SCISSOR_TEST);
}

// dumps the current framebuffer as a PPM (rows flipped): for --shot test renders.
bool writePpm(const char *path, int w, int h) {
  std::vector<unsigned char> px((size_t)w * h * 3);
  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  glReadPixels(0, 0, w, h, GL_RGB, GL_UNSIGNED_BYTE, px.data());
  FILE *f = std::fopen(path, "wb");
  if (!f) return false;
  std::fprintf(f, "P6\n%d %d\n255\n", w, h);
  for (int y = h - 1; y >= 0; y--) std::fwrite(&px[(size_t)y * w * 3], 1, (size_t)w * 3, f);
  std::fclose(f);
  return true;
}

// one status line to the log (score, combo, energy, hits...), every 5 s in play.
// one log line saying why a note was missed or cut badly, from game::Diag: tuning data for reach, speed and direction.
// reading it: closest = how near the blade came (the block is 0.4 m wide, so under ~20 cm in x/y with dz near 0 means it was in the
// block's path); dx/dy/dz = blade minus block centre; at = ms before (-) or after (+) the block's time.
void logWhy(const game::Event &e) {
  const game::Diag &d = session->diag(e.note);
  const mapper::Note &n = session->notes()[e.note];
  static const char *colour[2] = {"red", "blue"};
  if (e.kind == game::Event::Miss) {
    platform::log("game: miss note %d at %.1f s lane %d row %d %s dir %d | closest %.0f cm (dx %+.0f dy %+.0f dz %+.0f) at %+.0f ms | tip speed max %.1f m/s | touched slow %s",
                  e.note, n.time, n.lane, n.row, colour[n.color], n.dir, (double)d.closest * 100, (double)d.dx * 100, (double)d.dy * 100, (double)d.dz * 100, d.at * 1000,
                  (double)d.maxSpeed, d.touchedSlow ? "yes" : "no");
  } else {
    static const char *why[4] = {"?", "wrong colour", "wrong direction", "too slow"};
    platform::log("game: bad cut note %d at %.1f s lane %d row %d %s dir %d | %s | swung %.0f deg, block asked %s%.0f deg", e.note, n.time, n.lane, n.row, colour[n.color], n.dir,
                  why[d.reason], (double)d.swingDeg, d.needDeg > 900 ? "any " : "", d.needDeg > 900 ? 0.0 : (double)d.needDeg);
  }
}

void report(double now) {
  const game::Stats &st = session->stats();
  platform::log("game: %.1f s  score %ld  combo %d (best %d) x%d  energy %.0f%%  hit %d  miss %d  bad %d  %.1f%% of max", now, st.score, st.combo, st.maxCombo,
                st.multiplier, st.energy * 100, st.hits, st.misses, st.badCuts, session->maxScore() ? 100.0 * st.score / session->maxScore() : 0.0);
}

// every 5 s in the headset: how the frames went and what was switched on, so a slow stretch names its cause. U: ms, budget 16.7.
// mean/slowest: from the start of our work to the GPU being done. missed: 60 Hz slots with no new frame (the headset repeated an old one).
struct FrameLog {
  double since = 0, busy = 0, worst = 0, gap = 0, last = 0;
  int frames = 0, over = 0, missed = 0;
  void add(double t0, double t1) {
    if (!since) since = t0;
    if (t0 < since) return;
    const double ms = (t1 - t0) * 1000;
    busy += ms, worst = std::max(worst, ms), over += ms > 1000 / 60.0;
    if (last && t0 - last > 0.025) missed += (int)((t0 - last) * 60 + 0.5) - 1, gap = std::max(gap, (t0 - last) * 1000);
    last = t0, frames++;
    if (t1 - since < 5) return;
    platform::log("perf: %.1f fps, mean %.1f ms, slowest %.1f, over budget %d of %d, missed %d, longest gap %.0f ms | %s | background %s, stage %d, effects %d, blocks %s, sabers %s, glow %d, cuts %s, sparks %d",
                  frames / (t1 - since), busy / frames, worst, over, frames, missed, gap, screen == Screen::Playing ? kDiffNames[diff] : "menu", kBgNames[bgMode], stageFx, fxLevel,
                  render::blocksName(blockModel), render::sabersName(saberModel), !plainSabers, hotCuts ? "hot" : "simple", sparks);
    since = t1, busy = worst = gap = 0, frames = over = missed = 0;
  }
} frameLog;

#ifndef PULSE_RELEASE
// the self-test, in dev builds only, when bench.txt lies beside the songs: the demo's bot plays the same busy 12 s with each set of looks, silently;
// FrameLog tells how each went; then the title quits. nothing is saved. ref: AGENTS.md "self-test".
struct Bench {
  struct Look { const char *name; int bg, stage, fx, hot, spark; };
  static constexpr Look looks[] = {{"as a new player gets it", 0, 0, 8, 1, 1}, {"flat", 1, 0, 8, 1, 1}, {"3D", 2, 0, 8, 1, 1}, {"stage", 0, 1, 8, 1, 1}, {"effects 10", 0, 0, 10, 1, 1},
                                   {"simple cuts, no sparks", 0, 0, 8, 0, 0}, {"flat, all", 1, 1, 10, 1, 1}, {"3D, all", 2, 1, 10, 1, 1}, {"3D, all, effects 5", 2, 1, 5, 1, 1}};
  int at = -2;  // -2: not asked yet, -1: loading, then the look being shown
  double until = 0;
  void tick(bool vrOn) {
    const double t = platform::seconds();
    if (at == -2) {
      FILE *f = std::fopen(ASSETS "bench.txt", "r");
      if (!f) { at = 99; return; }
      std::fclose(f), at = -1, muted = true, until = t + 6;  // the headset settles
      platform::log("bench: started, headset %s", vrOn ? "on" : "off");
    }
    if (at == 99 || t < until) return;
    if (at == -1) {
      size_t k = 0;
      while (k < songs.size() && songs[k].path.find("Neon Run") == std::string::npos) k++;
      diff = 2, demoRun = true;
      if (k == songs.size() || !playSong(songs[k])) { platform::log("bench: no demo song"), at = 99, quitRequested = true; return; }
    }
    if (++at >= (int)std::size(looks)) { platform::log("bench: done"), at = 99, quitRequested = true; return; }
    const Look &l = looks[at];
    bgMode = l.bg, stageFx = l.stage, fxLevel = l.fx, hotCuts = l.hot, sparks = l.spark;
    render::setEffects(fxLevel);
    startSong();
    playPos = 38L * audio::kRate, session->restart(38);
    screen = Screen::Playing, autoplay = true, until = platform::seconds() + 12.5;
    frameLog = FrameLog(), frameLog.since = platform::seconds() + 1.5;  // two lines of 5 s, after a moment to settle
    platform::log("bench: %s", l.name);
  }
} bench;
#endif

}  // namespace

// startup order matters: platform::init -> render::init -> settings/scores -> library::scan -> VR (vr::init, vr_eyes::init, depth
// buffer on the eye framebuffer, vr::start) -> optional --screen/--shot/--video modes -> audio -> main loop. PS5 build ignores
// argv and scans the fixed dirs list; desktop takes flags (see header comment).
int main(int argc, char **argv) {
  bool wantVr = false, mouse = false, forceBot = false;
  const char *mp3Path = nullptr, *mapPath = nullptr, *shotPath = nullptr, *videoPath = nullptr, *screenName = nullptr;
  double shotAt = 0;
  double trailerAt = -1, trailerFor = 0;  // --video with --trailer START SECONDS: that part of the song, a new set of looks every two bars
  int lookIs[6] = {-1};  // --look PALETTE BACKGROUND STAGE BLOCKS SABERS EFFECTS, for pictures
  int shotPalette = -1, winW = 1280, winH = 720;
  std::vector<std::string> dirs;
#ifdef PLATFORM_PS5
  wantVr = true;
  dirs = {"/mnt/usb0/songs", "/mnt/usb1/songs", "/mnt/usb2/songs", "/mnt/usb3/songs", "/mnt/ext0/songs", "/mnt/ext1/songs", "/data/songs", "/download0/songs", "/app0/assets/songs"};
  (void)argc, (void)argv;
#else
  for (int i = 1; i < argc; i++) {
    if (!std::strcmp(argv[i], "--diff") && i + 1 < argc) diff = argv[++i][0] == 'e' ? (argv[i][1] == 'x' ? 3 : 0) : argv[i][0] == 'h' ? 2 : 1;
    else if (!std::strcmp(argv[i], "--songs") && i + 1 < argc) dirs.push_back(argv[++i]);
    else if (!std::strcmp(argv[i], "--screen") && i + 1 < argc) screenName = argv[++i];
    else if (!std::strcmp(argv[i], "--palette") && i + 1 < argc) shotPalette = std::atoi(argv[++i]);
    else if (!std::strcmp(argv[i], "--vr")) wantVr = true;
    else if (!std::strcmp(argv[i], "--mouse")) mouse = true;
    else if (!std::strcmp(argv[i], "--bot")) forceBot = true;
    else if (!std::strcmp(argv[i], "--video") && i + 1 < argc) videoPath = argv[++i];
    else if (!std::strcmp(argv[i], "--trailer") && i + 2 < argc) trailerAt = std::atof(argv[i + 1]), trailerFor = std::atof(argv[i + 2]), i += 2;
    else if (!std::strcmp(argv[i], "--look") && i + 6 < argc) { for (int &v : lookIs) v = std::atoi(argv[++i]); }
    else if (!std::strcmp(argv[i], "--size") && i + 2 < argc) winW = std::atoi(argv[i + 1]), winH = std::atoi(argv[i + 2]), i += 2;
    else if (!std::strcmp(argv[i], "--shot") && i + 2 < argc) shotAt = std::atof(argv[i + 1]), shotPath = argv[i + 2], i += 2;
    else if (!mp3Path) mp3Path = argv[i];
    else mapPath = argv[i];
  }
  if (dirs.empty()) {
    dirs.push_back("songs");
    if (const char *home = std::getenv("HOME")) dirs.push_back(std::string(home) + "/Music");
  }
#endif
  if (!platform::init("Pulse", winW, winH, false)) return 1;
  render::init();
  loadBladeAxis();
  loadSettings();
  if (lookIs[0] >= 0) paletteId = lookIs[0], bgMode = lookIs[1], stageFx = lookIs[2], blockModel = lookIs[3], saberModel = lookIs[4], fxLevel = lookIs[5], render::setPalette(paletteId, false), render::setBlocks(blockModel), render::setSabers(saberModel), render::setEffects(fxLevel);
  if (shotPalette >= 0) paletteId = shotPalette, render::setPalette(paletteId, paletteSwap);
  scores::init(shotPath || videoPath ? STORAGE "scores-test.txt" : STORAGE "scores.txt");
  songs = library::scan(dirs);
  platform::log("game: %zu songs found", songs.size());

  bool vrOn = false;
  if (wantVr && vr::init(platform::user()) && vr_eyes::init()) {
    static unsigned depth;
    const int e = vr_eyes::eye();
    glCreateRenderbuffers(1, &depth);
    glNamedRenderbufferStorage(depth, GL_DEPTH_COMPONENT32F, e * 2, e);
    glNamedFramebufferRenderbuffer(vr_eyes::framebuffer(), GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
    vrOn = vr::start(vr_eyes::targets());
    vrActive = vrOn;
  }
  platform::log("game: headset %s, blade along %s", vrOn ? "on" : vr::status(), kAxisNames[bladeAxis]);
  platform::notify(vrOn ? "Pulse: stick to move, trigger to choose" : "Pulse: no headset, TV view");
  autoplay = restAutoplay = forceBot || (!vrOn && !mouse);

  // A song named on the command line plays straight away, with its map as given: for tests and videos.
  if (mp3Path && mapPath) {
    if (!mapper::read(mapPath, song) || song.maps.size() < 4 || !audio::decodeMp3(mp3Path, track)) {
      platform::log("game: cannot load %s / %s (failed)", mp3Path, mapPath);
      return 1;
    }
    songLoaded = true, songId = "direct", songTitle = mp3Path;
    screen = Screen::Playing;
    startSong();
  } else if (screenName && !std::strcmp(screenName, "select")) {
    screen = Screen::Select;
  } else if (screenName && !std::strncmp(screenName, "help", 4)) {
    screen = Screen::Help, helpPage = screenName[4] == '2' ? 1 : 0;
  } else if (screenName && !std::strcmp(screenName, "options")) {
    screen = Screen::Options;
  } else if (screenName && !std::strcmp(screenName, "visuals")) {
    screen = Screen::Visuals;
  } else if (screenName && !std::strcmp(screenName, "results")) {
    if (songs.empty() || !loadSongEntry(songs[0])) return 1;
    screen = Screen::Playing;
    startSong();
  }

#ifndef PLATFORM_PS5
  if (videoPath) {
    if (screen != Screen::Playing) return 2;
    platform::poll();
    autoplay = true;
    const int w = platform::width(), h = platform::height();
    char cmd[2048];
    std::snprintf(cmd, sizeof cmd,
                  "ffmpeg -loglevel error -y -f rawvideo -pix_fmt rgb24 -s %dx%d -r 60 -i - %s %g -i '%s' -vf 'vflip,crop=trunc(iw/2)*2:trunc(ih/2)*2' -c:v libx264 -preset fast -crf 18 "
                  "-pix_fmt yuv420p -c:a aac -b:a 192k -shortest '%s'",
                  w, h, trailerAt >= 0 ? "-ss" : "-itsoffset", trailerAt >= 0 ? trailerAt : kLeadIn, mp3Path ? mp3Path : songs[0].path.c_str(), videoPath);
    FILE *ff = popen(cmd, "w");
    if (!ff) return 1;
    std::vector<unsigned char> px((size_t)w * h * 3);
    const double end = trailerAt >= 0 ? trailerAt + trailerFor : track.frames() / (double)audio::kRate;
    double sim = -kLeadIn;
    struct Look { int palette, bg, stage, blocks, sabers, fx; };
    static const Look looks[] = {{0, 1, 0, 0, 0, 4}, {1, 1, 1, 1, 2, 7}, {2, 2, 0, 2, 1, 8}, {0, 2, 1, 3, 3, 10}, {3, 1, 1, 2, 2, 8}, {1, 2, 1, 1, 1, 10}, {2, 2, 0, 0, 3, 8}, {0, 2, 1, 2, 2, 10}};
    for (double t = -kLeadIn; t < end; t += 1.0 / 60) {
      if (trailerAt >= 0 && t >= trailerAt) {
        const Look &l = looks[(int)((t - trailerAt) / (480 / song.bpm)) % 8];
        paletteId = l.palette, bgMode = l.bg, stageFx = l.stage, blockModel = l.blocks, saberModel = l.sabers, fxLevel = l.fx, hotCuts = sparks = true, plainSabers = false;
        render::setPalette(paletteId, false), render::setBlocks(blockModel), render::setSabers(saberModel), render::setEffects(fxLevel);
      }
      for (; sim <= t; sim += 1.0 / 120) {
        for (int c = 0; c < 2; c++) sabers[c] = bot->pose(c, sim);
        pushTrails(sim);
        session->update(sim, sabers);
        for (const game::Event &e : session->takeEvents())
          if (e.kind == game::Event::Hit || e.kind == game::Event::BadCut) effects.push_back(cutFx(e, sim));
      }
      if (t < trailerAt) continue;
      refreshPanel();
      drawFlat(t);
      glPixelStorei(GL_PACK_ALIGNMENT, 1);
      glReadPixels(0, 0, w, h, GL_RGB, GL_UNSIGNED_BYTE, px.data());
      std::fwrite(px.data(), 1, px.size(), ff);
      if ((int)(t * 60) % 600 == 0) report(t);
    }
    report(end);
    return pclose(ff) == 0 ? 0 : 1;
  }
#endif
  if (shotPath) {
    // Play on the bot up to the moment (or through to the results) and write one frame, to look at it without a screen.
    platform::poll();
    autoplay = true;
    double at = shotAt;
    if (screen == Screen::Playing) {
      const bool toEnd = screenName && !std::strcmp(screenName, "results");
      const double stop = toEnd ? track.frames() / (double)audio::kRate + 1.5 : shotAt;
      for (double t = std::max(-kLeadIn, toEnd ? -kLeadIn : shotAt - 8); t <= stop; t += 1.0 / 90) {
        for (int c = 0; c < 2; c++) sabers[c] = bot->pose(c, t);
        pushTrails(t);
        session->update(t, sabers);
        for (const game::Event &e : session->takeEvents())
          if (e.kind == game::Event::Hit || e.kind == game::Event::BadCut) effects.push_back(cutFx(e, t));
      }
      if (toEnd) finishRun(), at = stop;
      else report(shotAt);
    }
    refreshPanel();
    vr::Frame f;
    if (vrOn && vr::begin(f)) {  // --vr --shot: both eyes as the headset gets them (no bloom), side by side
      double best = 1e9;
      for (int k = 0; k < 40; k++) { glFinish(); const double a = platform::seconds(); drawEyes(f, at), glFinish(); best = std::min(best, platform::seconds() - a); }
      platform::log("perf: both eyes %.2f ms", best * 1000);
      return writePpm(shotPath, vr_eyes::eye() * 2, vr_eyes::eye()) ? 0 : 1;
    }
    drawFlat(at);
    return writePpm(shotPath, platform::width(), platform::height()) ? 0 : 1;
  }
  if (!platform::startAudio(fill, audio::kRate)) platform::log("game: no audio");

  uint32_t last = 0;
  double lastNow = -1e9, nextReport = 0;
  while (platform::poll() && !quitRequested) {
#ifndef PULSE_RELEASE
    bench.tick(vrOn);  // before `now`: it sets the song clock
#endif
    const double now = playPos / (double)audio::kRate;
    vr::Frame f;
    const bool frame = vrOn && vr::begin(f);
    const double frameStart = platform::seconds();
    const bool inSong = screen == Screen::Playing;
    if (vrOn) vr::vibrate(inSong && !paused && platform::seconds() < headUntil ? headLevel : 0.0f);
    // The bot's hands (the simulated headset follows them, so the hand-to-saber path is the one tested).
    if (inSong && autoplay)
      for (int c = 0; c < 2; c++) {
        sabers[c] = bot->pose(c, now);
#ifndef PLATFORM_PS5
        const float pos[3] = {sabers[c].base.x, sabers[c].base.y, sabers[c].base.z}, q[4] = {0, 0, 0, 1};
        vr::simulateHand(c, pos, q);
#endif
      }
    sense = 0, senseX = senseY = 0;
    vr::Hand hands[2];
    bool tracked[2] = {false, false};
    if (frame)
      for (int c = 0; c < 2; c++) {
        vr::hand(c, hands[c]);
        takeSense(hands[c]);
        tracked[c] = hands[c].tracked;
      }
    for (int c = 0; c < 2; c++) {
      if (!frame || !tracked[c]) continue;
#ifdef PLATFORM_PS5
      if (!(inSong && autoplay)) sabers[c] = saberFrom(hands[c]);
#else
      sabers[c] = saberFrom(hands[c]);
#endif
    }
    // one-handed play: the hand that is not playing carries no saber (parked out of sight, below the floor)
    if (inSong && playHands) sabers[playHands == 1 ? 1 : 0] = {{0, -10, 0}, {0, -10, 0}};
    if (mouse && !frame) {
      float mx, my;
      int buttons;
      if (platform::mouse(mx, my, buttons)) {
        const float aspect = (float)platform::width() / platform::height();
        const float x = mx * 0.7f * aspect * 2.25f, y = 1.7f + my * 0.7f * 2.25f;
        sabers[buttons ? 0 : 1] = {{x, y, -0.35f}, {x, y, -1.35f}};
      }
    }

    const Nav nav = readNav();
    const uint32_t padButtons = platform::pad().buttons, held = padButtons | sense;
    const uint32_t edge = held & ~last;
    last = held;
    if (edge & (platform::BTN_R3 | platform::BTN_L3)) vr::recenter(), userCentred = true;

    switch (screen) {
      case Screen::Title:
        step(titleSel, 5, nav);
        if (nav.select) {
          titleNote.clear();
          if (titleSel == 0) screen = Screen::Select;
          else if (titleSel == 1) startDemo();
          else if (titleSel == 2) screen = Screen::Help, helpPage = 0;
          else if (titleSel == 3) screen = Screen::Options, optionSel = 0, optionNote.clear();
          else quitRequested = true;
        }
        break;
      case Screen::Help:
        if (nav.left) helpPage = std::max(0, helpPage - 1);
        if (nav.right || nav.select) helpPage = std::min(kHelpPages - 1, helpPage + 1);
        if (nav.back || (nav.select && helpPage == kHelpPages - 1 && !nav.right)) screen = Screen::Title;
        break;
      case Screen::Options:
      case Screen::Visuals: {
        const bool visuals = screen == Screen::Visuals;
        const std::vector<Opt> &page = visuals ? kVisualsPage : kOptionsPage;
        int &sel = visuals ? visualSel : optionSel;
        const int was = sel, dir = (nav.right ? 1 : 0) - (nav.left ? 1 : 0), by = dir ? dir : 1;
        step(sel, (int)page.size(), nav);
        if (sel != was) optionNote.clear();
        auto turn = [&](int &value, int count) { value = (value + by + count) % count; };
        const Screen up = visuals ? Screen::Options : Screen::Title;  // where BACK goes
        const Opt o = page[sel];
        if (o == Opt::Visuals || o == Opt::Rescan || o == Opt::Back) {
          if (nav.select && o == Opt::Visuals) screen = Screen::Visuals, visualSel = 0, optionNote.clear();
          else if (nav.select && o == Opt::Back) screen = up;
          else if (nav.select) {
            const std::string keep = songs.empty() ? "" : songs[songSel].id;
            songs = library::scan(dirs);
            songSel = 0;
            for (size_t i = 0; i < songs.size(); i++)
              if (songs[i].id == keep) songSel = (int)i;
            artFor.clear();
            optionNote = songs.empty() ? "NO SONGS FOUND" : "FOUND " + std::to_string(songs.size()) + " SONGS";
            platform::log("game: rescan, %zu songs", songs.size());
          }
        } else if (dir || nav.select) {
          switch (o) {
            case Opt::SwapHands: paletteSwap = !paletteSwap; break;
            case Opt::PlayArea: turn(playArea, 3); break;
            case Opt::Hands: turn(playHands, 3), infoKey.clear(); break;
            case Opt::Seated: seated = !seated; break;
            case Opt::Hints: showHints = !showHints; break;
            case Opt::Colours: turn(paletteId, render::paletteCount()); break;
            case Opt::Blocks: turn(blockModel, render::blocksCount()); break;
            case Opt::Sabers: turn(saberModel, render::sabersCount()); break;
            case Opt::SaberGlow: plainSabers = !plainSabers; break;
            case Opt::Cuts: hotCuts = !hotCuts; break;
            case Opt::Sparks: sparks = !sparks; break;
            case Opt::Background: turn(bgMode, 3); break;
            case Opt::Stage: stageFx = !stageFx; break;
            case Opt::Effects: fxLevel = dir ? std::clamp(fxLevel + dir, 0, 10) : (fxLevel + 1) % 11; break;  // the stick stops at the ends, the trigger goes round
            default: break;
          }
          saveSettings();
        }
        if (nav.back) screen = up;
        break;
      }
      case Screen::Select:
        if (nav.back) screen = Screen::Title;
        if (songs.empty()) break;
        step(songSel, (int)songs.size(), nav);
        if (nav.left) diff = std::max(0, diff - 1);
        if (nav.right) diff = std::min(3, diff + 1);
        if (nav.reroll) {
          int &sd = seeds[songs[songSel].id];
          sd = sd < 1 ? 2 : sd % 99 + 1;
          saveSeeds();
        }
        if (nav.select) {
          statusLine.clear();
          if (!playSong(songs[songSel])) statusLine = "COULD NOT READ THAT SONG";
        }
        break;
      case Screen::Playing: {
        if (demoRun) {
          // any button, trigger or stick push ends the demo
          if (edge || nav.up || nav.down || nav.left || nav.right || nav.select || nav.back || nav.options || nav.reroll) {
            stopDemo();
            break;
          }
        } else if (nav.options) paused = !paused, pauseSel = 0, playing = !paused;
        if (paused) {
          step(pauseSel, 4, nav);
          if (nav.back) paused = false, playing = true;
          if (nav.select) {
            if (pauseSel == 0) paused = false, playing = true;
            else if (pauseSel == 1) startSong();
            else if (pauseSel == 2) paused = false, playing = false, screen = Screen::Select;
            else quitRequested = true;
          }
          break;
        }
        if (padButtons & ~last & platform::BTN_CIRCLE) autoplay = !autoplay, platform::log("game: autoplay %s", autoplay ? "on" : "off");
        if (padButtons & ~last & platform::BTN_SQUARE) {
          bladeAxis = (bladeAxis + 1) % 6;
          saveBladeAxis();
          platform::log("game: blade along controller %s", kAxisNames[bladeAxis]);
        }
        if (now != lastNow) {
          pushTrails(now);
          session->update(now, sabers);
          for (const game::Event &e : session->takeEvents()) {
            if (e.kind == game::Event::Hit) effects.push_back(cutFx(e, now)), click(now, e.color), buzz(e.color, 0.6f);
            else if (e.kind == game::Event::BadCut) effects.push_back(cutFx(e, now)), buzz(e.color, 0.3f), autoplay ? void() : headBuzz(0.15f, 0.06);
            if (e.kind == game::Event::Miss || e.kind == game::Event::BadCut) logWhy(e);
          }
          game::Vec3 meet;
          if (const float hard = clash.update(now, sabers, meet)) {
            effects.push_back({meet, 2, now, {}}), click(now, 2);
            buzz(0, hard), buzz(1, hard);
            headBuzz(0.25f + 0.45f * hard, 0.12);
          }
          if (effects.size() > 200) effects.erase(effects.begin(), effects.begin() + 100);
        }
        if (platform::seconds() >= nextReport) {
          nextReport = platform::seconds() + 5;
          if (now > 0) report(now);
        }
        if (now > song.duration + 1) demoRun ? stopDemo() : finishRun();
        break;
      }
      case Screen::Results:
        step(resultSel, 3, nav);
        if (nav.back) screen = Screen::Select;
        if (nav.select) {
          if (resultSel == 0) screen = Screen::Playing, startSong();
          else if (resultSel == 1) {
            int &sd = seeds[songs[songSel].id];
            sd = sd < 1 ? 2 : sd % 99 + 1;
            saveSeeds();
            if (!playSong(songs[songSel])) screen = Screen::Select, statusLine = "COULD NOT READ THAT SONG";
          } else screen = Screen::Select;
        }
        break;
    }
    lastNow = now;

    refreshPanel();
    if (frame) {
      drawEyes(f, now);
      glFinish();
      vr_eyes::fill(f.buffer);
      frameLog.add(frameStart, platform::seconds());
      vr::submit();
    }
#ifdef PLATFORM_PS5
    if (vrOn) {
      vr::waitSlot();
      continue;
    }
#endif
    drawFlat(now);
    char title[200];
    if (screen == Screen::Playing) {
      const game::Stats &st = session->stats();
      std::snprintf(title, sizeof title, "Pulse | %s | %s | score %ld  combo %d x%d  miss %d bad %d | %s", clip(songTitle, 30).c_str(), kDiffNames[diff], st.score, st.combo,
                    st.multiplier, st.misses, st.badCuts, autoplay ? "AUTOPLAY" : "playing");
    } else {
      std::snprintf(title, sizeof title, "Pulse");
    }
    platform::setTitle(title);
    platform::swap();
  }
  if (vrOn) vr::stop();
  platform::shutdown();
  return 0;
}
