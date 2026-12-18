#include <Geode/Geode.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/utils/file.hpp>

#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <map>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

using namespace geode::prelude;

namespace fw {
	// In GD 2.2091 the progress counter was measured to grow by 2 per physics step.
	inline constexpr int kProgressPerStep = 2;
	// Tuning knob: inject recorded inputs this many raw units earlier/later.
	inline constexpr int kReplayLead = 0;
	// Deaths at or below this raw progress are treated as spurious (attempt start).
	inline constexpr int kMinDeathRaw = 10;

	// ---- sweep settings ----
	inline constexpr int kSweepEvents = 3;     // how many inputs to test per sweep
	inline constexpr int kSweepRange = 4;      // test shifts from -range to +range (in steps)
	inline constexpr int kSurviveClicks = 3;   // must survive this many following clicks

	enum class Mode { Off, Record, Replay };

	struct Event {
		int raw;
		int button;
		bool down;
		bool player1;
	};

	struct CheckpointSnap {
		size_t macroSize;
		int raw;
		std::array<bool, 8> held1;
		std::array<bool, 8> held2;
	};

	struct Sweep {
		bool active = false;
		bool awaiting = false;
		std::vector<std::pair<size_t, int>> tests;
		size_t current = 0;
		std::vector<Event> base;
		int targetEnd = 0;
		// event index -> list of (shift, status): 0 = died, 1 = survived, 2 = skipped
		std::map<size_t, std::vector<std::pair<int, int>>> results;
	};

	inline Mode mode = Mode::Off;
	inline std::vector<Event> macro;
	inline size_t replayIndex = 0;
	inline int injectedDowns = 0;
	inline bool injecting = false;
	inline bool deathReported = false;
	// true only if the current attempt was started while in Replay mode
	inline bool replayActive = false;
	// after "Take over": release buttons that the replay was still holding
	inline bool pendingRelease = false;
	inline int depth = 0;
	inline float macroTps = 0.f;
	inline std::string resultText;
	inline Sweep sweep;

	inline std::array<bool, 8> held1{};
	inline std::array<bool, 8> held2{};
	inline std::unordered_map<void*, CheckpointSnap> checkpoints;

	inline int clickCount = 0;
	inline int lastClickStep = -1;
	inline int currentStep = 0;
	inline float measuredTps = 0.f;

	inline char const* modeName() {
		switch (mode) {
			case Mode::Record: return "REC";
			case Mode::Replay: return "PLAY";
			default: return "OFF";
		}
	}

	inline int totalDowns() {
		int n = 0;
		for (auto const& e : macro) if (e.down) n++;
		return n;
	}

	inline bool anyHeld() {
		for (bool b : held1) if (b) return true;
		for (bool b : held2) if (b) return true;
		return false;
	}

	inline void resetAttempt() {
		replayIndex = 0;
		injectedDowns = 0;
		deathReported = false;
		replayActive = (mode == Mode::Replay);
		pendingRelease = false;
		held1.fill(false);
		held2.fill(false);
		clickCount = 0;
		lastClickStep = -1;
		if (mode == Mode::Record) macro.clear();
	}

	inline void reportDeath(int rawNow, char const* source) {
		if (mode != Mode::Replay || !replayActive) return;
		if (deathReported) return;
		if (rawNow <= kMinDeathRaw) {
			log::info("FW death ignored (spurious, raw={}, source={})", rawNow, source);
			return;
		}
		deathReported = true;
		if (sweep.active) return; // sweep shows its own progress text
		int step = rawNow / kProgressPerStep;
		std::string prev = replayIndex > 0
			? fmt::format("{}", macro[replayIndex - 1].raw / kProgressPerStep) : "-";
		std::string next = replayIndex < macro.size()
			? fmt::format("{}", macro[replayIndex].raw / kProgressPerStep) : "end of macro";
		resultText = fmt::format(
			"DIED at step {} after click {}/{} (last input step {}, next {})",
			step, injectedDowns, totalDowns(), prev, next
		);
		log::info("FW replay result [{}]: {}", source, resultText);
	}

	inline void reportComplete(int rawNow) {
		if (mode != Mode::Replay || !replayActive || deathReported) return;
		deathReported = true;
		if (sweep.active) return;
		resultText = fmt::format(
			"COMPLETED at step {} (clicks {}/{})",
			rawNow / kProgressPerStep, injectedDowns, totalDowns()
		);
		log::info("FW replay result: {}", resultText);
	}

	// Called after the game respawned the player at a practice checkpoint.
	inline bool restoreCheckpoint(void* cp, int rawNow) {
		auto it = checkpoints.find(cp);
		if (it == checkpoints.end()) {
			log::warn("FW checkpoint: not found in table, falling back to full reset");
			return false;
		}
		auto const& s = it->second;
		if (rawNow != s.raw) {
			log::warn(
				"FW WARNING: progress not restored by checkpoint (checkpoint raw={}, now raw={})",
				s.raw, rawNow
			);
		}
		deathReported = false;
		replayActive = (mode == Mode::Replay);
		pendingRelease = false;
		held1 = s.held1;
		held2 = s.held2;
		if (mode == Mode::Record) {
			replayIndex = 0;
			if (macro.size() > s.macroSize) {
				macro.erase(macro.begin() + s.macroSize, macro.end());
			}
		} else if (mode == Mode::Replay) {
			// continue the macro from the checkpoint position
			replayIndex = 0;
			injectedDowns = 0;
			while (replayIndex < macro.size() && macro[replayIndex].raw <= rawNow) {
				if (macro[replayIndex].down) injectedDowns++;
				replayIndex++;
			}
		} else {
			replayIndex = 0;
		}
		log::info(
			"FW checkpoint restored: raw={} macroEvents={} replayIndex={}",
			rawNow, macro.size(), replayIndex
		);
		return true;
	}

	inline void recordInput(int raw, int button, bool down, bool p1) {
		if (button < 0 || button >= 8) return;
		auto& held = p1 ? held1 : held2;
		// skip stray releases (e.g. the one at attempt start or at respawn)
		if (!down && !held[button]) return;
		held[button] = down;
		macro.push_back({ raw, button, down, p1 });
		macroTps = measuredTps;
	}

	inline void announce(char const* text) {
		FLAlertLayer::create("Frame Windows", text, "OK")->show();
	}

	// ---- saving / loading (single slot: macro.txt in the mod save folder) ----

	inline std::string serializeMacro() {
		std::string out = fmt::format("FWMACRO 1\ntps {}\n", static_cast<int>(std::lround(macroTps)));
		for (auto const& e : macro) {
			out += fmt::format("{} {} {} {}\n", e.raw, e.button, e.down ? 1 : 0, e.player1 ? 1 : 0);
		}
		return out;
	}

	inline bool parseMacro(std::string const& text, std::vector<Event>& out, float& tps) {
		std::istringstream in(text);
		std::string tag;
		int version = 0;
		if (!(in >> tag >> version) || tag != "FWMACRO" || version != 1) return false;
		std::string key;
		float t = 0.f;
		if (!(in >> key >> t) || key != "tps") return false;
		int raw, button, down, p1;
		while (in >> raw >> button >> down >> p1) {
			out.push_back({ raw, button, down != 0, p1 != 0 });
		}
		tps = t;
		return !out.empty();
	}

	inline std::string saveMacro() {
		if (macro.empty()) return "Nothing to save: the macro is empty.";
		auto dir = Mod::get()->getSaveDir();
		(void)utils::file::createDirectoryAll(dir);
		auto res = utils::file::writeStringSafe(dir / "macro.txt", serializeMacro());
		if (res.isErr()) return fmt::format("Save failed: {}", res.unwrapErr());
		return fmt::format("Saved {} events (TPS {:.0f}).", macro.size(), macroTps);
	}

	inline std::string loadMacro() {
		auto res = utils::file::readString(Mod::get()->getSaveDir() / "macro.txt");
		if (res.isErr()) return fmt::format("Load failed: {}", res.unwrapErr());
		std::vector<Event> events;
		float tps = 0.f;
		if (!parseMacro(res.unwrap(), events, tps)) {
			return "Load failed: the file is not a valid macro.";
		}
		macro = std::move(events);
		macroTps = tps;
		replayIndex = 0;
		resultText.clear();
		return fmt::format(
			"Loaded {} events (TPS {:.0f}). Choose Replay and press Restart.",
			macro.size(), macroTps
		);
	}

	// ---- sweep: test shifted copies of the macro ----

	inline int startSweep(size_t firstEvent) {
		sweep = Sweep{};
		sweep.base = macro;
		size_t last = std::min(macro.size(), firstEvent + static_cast<size_t>(kSweepEvents));
		for (size_t i = firstEvent; i < last; i++) {
			for (int s = -kSweepRange; s <= kSweepRange; s++) {
				sweep.tests.push_back({ i, s });
			}
		}
		sweep.active = !sweep.tests.empty();
		if (sweep.active) mode = Mode::Replay;
		return static_cast<int>(sweep.tests.size());
	}

	inline void sweepFinishTest(bool ok) {
		if (!sweep.active || !sweep.awaiting) return;
		auto [idx, shift] = sweep.tests[sweep.current];
		sweep.results[idx].push_back({ shift, ok ? 1 : 0 });
		log::info("FW sweep: event #{} shift {:+d} -> {}", idx, shift, ok ? "OK" : "FAIL");
		sweep.awaiting = false;
		sweep.current++;
	}

	// Sets up the next test (a shifted copy of the macro). Returns false when all tests are done.
	inline bool sweepPrepareNext() {
		while (sweep.current < sweep.tests.size()) {
			auto [idx, shift] = sweep.tests[sweep.current];
			int prevRaw = idx > 0 ? sweep.base[idx - 1].raw : -1;
			int nextRaw = (idx + 1 < sweep.base.size()) ? sweep.base[idx + 1].raw : INT_MAX;
			int newRaw = sweep.base[idx].raw + shift * kProgressPerStep;

			// a shifted input must stay strictly between its neighbours
			if (newRaw <= prevRaw || newRaw >= nextRaw || newRaw < 0) {
				sweep.results[idx].push_back({ shift, 2 });
				sweep.current++;
				continue;
			}

			macro = sweep.base;
			macro[idx].raw = newRaw;

			// success = alive when the K-th following press is reached (or end of macro)
			int target = sweep.base.back().raw;
			int downs = 0;
			for (size_t j = idx + 1; j < sweep.base.size(); j++) {
				if (sweep.base[j].down && ++downs == kSurviveClicks) {
					target = sweep.base[j].raw;
					break;
				}
			}
			sweep.targetEnd = std::max(target, newRaw + kProgressPerStep);
			sweep.awaiting = true;

			resetAttempt();
			resultText = fmt::format(
				"SWEEP {}/{}: input #{} shift {:+d}",
				sweep.current + 1, sweep.tests.size(), idx, shift
			);
			return true;
		}
		return false;
	}

	inline std::string rangesText(std::vector<int> const& v) {
		if (v.empty()) return "none";
		std::string out;
		size_t i = 0;
		while (i < v.size()) {
			size_t j = i;
			while (j + 1 < v.size() && v[j + 1] == v[j] + 1) j++;
			if (!out.empty()) out += ", ";
			out += (i == j) ? fmt::format("{:+d}", v[i]) : fmt::format("{:+d}..{:+d}", v[i], v[j]);
			i = j + 1;
		}
		return out;
	}

	inline std::string buildSweepReport() {
		double tps = macroTps > 0.f ? macroTps : 240.0;
		std::string out = fmt::format(
			"Sweep: TPS {:.0f}, survive {} clicks, shifts +-{} steps\n",
			tps, kSurviveClicks, kSweepRange
		);
		for (auto const& [idx, list] : sweep.results) {
			auto const& ev = sweep.base[idx];
			std::map<int, int> status;
			std::vector<int> ok;
			for (auto const& [s, st] : list) {
				status[s] = st;
				if (st == 1) ok.push_back(s);
			}
			std::sort(ok.begin(), ok.end());

			std::string head = fmt::format(
				"#{} {} @step {}: ", idx, ev.down ? "down" : "up", ev.raw / kProgressPerStep
			);
			if (!(status.count(0) && status[0] == 1)) {
				out += head + "BASE FAIL (recorded timing dies here)\n";
				continue;
			}

			// continuous run of working shifts around the recorded timing
			int lo = 0, hi = 0;
			while (status.count(lo - 1) && status[lo - 1] == 1) lo--;
			while (status.count(hi + 1) && status[hi + 1] == 1) hi++;
			int n = hi - lo + 1;
			bool atLimit = (lo == -kSweepRange || hi == kSweepRange);
			bool blocked =
				(status.count(lo - 1) && status[lo - 1] == 2) ||
				(status.count(hi + 1) && status[hi + 1] == 2);

			out += head + fmt::format(
				"{}{} steps ({:+d}..{:+d}) = {:.2f} f@240 = {:.0f} fps FP",
				atLimit ? ">=" : "", n, lo, hi, n * 240.0 / tps, tps / n
			);
			if (blocked) out += " [limited by neighbor input]";
			if (static_cast<int>(ok.size()) != n) {
				out += fmt::format(" [all working shifts: {}]", rangesText(ok));
			}
			out += "\n";
		}
		return out;
	}

	// Restore the original macro and leave sweep mode.
	inline void stopSweep() {
		if (!sweep.base.empty()) macro = sweep.base;
		sweep.active = false;
		sweep.awaiting = false;
		mode = Mode::Off;
	}

	inline void finishSweep() {
		auto report = buildSweepReport();
		stopSweep();

		std::istringstream lines(report);
		std::string line;
		while (std::getline(lines, line)) log::info("FW sweep result: {}", line);

		auto dir = Mod::get()->getSaveDir();
		(void)utils::file::createDirectoryAll(dir);
		(void)utils::file::writeStringSafe(dir / "sweep.txt", report);

		resultText = "Sweep finished. Report saved to sweep.txt";
		announce(report.c_str());
	}
}

class $modify(FWBaseGameLayer, GJBaseGameLayer) {
	void processCommands(float dt, bool a, bool b) {
		if (PlayLayer::get()) {
			int progress = m_gameState.m_currentProgress;

			if (fw::mode == fw::Mode::Replay) {
				while (
					fw::replayIndex < fw::macro.size() &&
					fw::macro[fw::replayIndex].raw <= progress + fw::kReplayLead
				) {
					auto const e = fw::macro[fw::replayIndex++];
					if (e.down) fw::injectedDowns++;
					if (e.button >= 0 && e.button < 8) {
						(e.player1 ? fw::held1 : fw::held2)[e.button] = e.down;
					}
					fw::injecting = true;
					this->handleButton(e.down, e.button, e.player1);
					fw::injecting = false;
				}
			} else if (fw::mode == fw::Mode::Record && fw::pendingRelease) {
				fw::pendingRelease = false;
				for (int p = 0; p < 2; p++) {
					for (int btn = 0; btn < 8; btn++) {
						bool isP1 = (p == 0);
						bool isHeld = isP1 ? fw::held1[btn] : fw::held2[btn];
						if (!isHeld) continue;
						fw::injecting = true;
						this->handleButton(false, btn, isP1);
						fw::injecting = false;
						fw::recordInput(progress, btn, false, isP1);
					}
				}
			}
		}
		GJBaseGameLayer::processCommands(dt, a, b);
	}

	void handleButton(bool down, int button, bool isPlayer1) {
		// while replaying, ignore real touches
		if (fw::mode == fw::Mode::Replay && !fw::injecting) return;

		bool outer = (fw::depth == 0);
		int raw = m_gameState.m_currentProgress;
		int step = raw / fw::kProgressPerStep;

		fw::depth++;
		// no per-input logging during a sweep (hundreds of runs)
		if (outer && !fw::sweep.active) {
			log::info(
				"FW input: {} button={} p1={} raw={} step={}{}{}",
				down ? "down" : "up", button, isPlayer1, raw, step,
				(raw % fw::kProgressPerStep != 0) ? " ODD" : "",
				fw::injecting ? " (replay)" : ""
			);
		}
		GJBaseGameLayer::handleButton(down, button, isPlayer1);
		fw::depth--;

		if (!outer) return;

		if (down) {
			fw::clickCount++;
			fw::lastClickStep = step;
		}
		if (fw::mode == fw::Mode::Record && !fw::injecting) {
			fw::recordInput(raw, button, down, isPlayer1);
		}
	}
};

class $modify(FWPlayLayer, PlayLayer) {
	struct Fields {
		CCLabelBMFont* label = nullptr;
		CCLabelBMFont* resultLabel = nullptr;
		int lastStep = 0;
		int stepAcc = 0;
		float timeAcc = 0.f;
	};

	void setupHasCompleted() {
		PlayLayer::setupHasCompleted();

		auto winSize = CCDirector::sharedDirector()->getWinSize();

		auto label = CCLabelBMFont::create("Step: 0", "bigFont.fnt");
		label->setScale(0.35f);
		label->setAnchorPoint({ 0.f, 1.f });
		label->setPosition({ 8.f, winSize.height - 8.f });
		label->setID("step-label"_spr);
		this->addChild(label, 100);
		m_fields->label = label;

		auto resultLabel = CCLabelBMFont::create("", "bigFont.fnt");
		resultLabel->setScale(0.3f);
		resultLabel->setAnchorPoint({ 0.f, 1.f });
		resultLabel->setPosition({ 8.f, winSize.height - 22.f });
		resultLabel->setID("result-label"_spr);
		this->addChild(resultLabel, 100);
		m_fields->resultLabel = resultLabel;

		fw::checkpoints.clear();
		fw::resetAttempt();
	}

	CheckpointObject* createCheckpoint() {
		auto cp = PlayLayer::createCheckpoint();
		if (cp) {
			int raw = m_gameState.m_currentProgress;
			// during a replay the "macro position" is the number of events already played
			size_t macroSize = (fw::mode == fw::Mode::Replay) ? fw::replayIndex : fw::macro.size();
			fw::checkpoints[cp] = { macroSize, raw, fw::held1, fw::held2 };
			if (!fw::sweep.active) {
				log::info("FW checkpoint created: raw={} macroPos={}", raw, macroSize);
			}
		}
		return cp;
	}

	void destroyPlayer(PlayerObject* player, GameObject* object) {
		int raw = m_gameState.m_currentProgress;
		bool wasDead = player && player->m_isDead;
		PlayLayer::destroyPlayer(player, object);
		bool nowDead = player && player->m_isDead;

		// the game also calls destroyPlayer without killing the player,
		// so only a real change of the "dead" flag counts as a death
		if (!wasDead && nowDead) {
			if (!fw::sweep.active) {
				log::info(
					"FW death: raw={} mode={} replayIndex={} downs={}",
					raw, fw::modeName(), fw::replayIndex, fw::injectedDowns
				);
			}
			fw::reportDeath(raw, "destroyPlayer");
			// dying after the target point still counts as surviving
			if (fw::sweep.active && fw::sweep.awaiting) {
				fw::sweepFinishTest(raw >= fw::sweep.targetEnd);
			}
		}
	}

	void levelComplete() {
		int raw = m_gameState.m_currentProgress;
		fw::reportComplete(raw);

		if (fw::sweep.active && fw::sweep.awaiting) {
			fw::sweepFinishTest(true);
		}

		// finishing the level ends a recording: keep the macro and save it
		if (fw::mode == fw::Mode::Record) {
			fw::mode = fw::Mode::Off;
			auto saved = fw::saveMacro();
			fw::resultText = fmt::format(
				"Recording finished at step {} ({} events). {}",
				raw / fw::kProgressPerStep, fw::macro.size(), saved
			);
			log::info("FW record finished: {}", fw::resultText);
		}

		PlayLayer::levelComplete();
	}

	void resetLevel() {
		int rawBefore = m_gameState.m_currentProgress;
		bool dead = m_player1 && m_player1->m_isDead;
		if (!fw::sweep.active) {
			log::info(
				"FW resetLevel: raw={} dead={} mode={} replayIndex={} downs={} reported={} practice={}",
				rawBefore, dead, fw::modeName(), fw::replayIndex, fw::injectedDowns,
				fw::deathReported, m_isPracticeMode
			);
		}
		if (dead) fw::reportDeath(rawBefore, "resetLevel");

		PlayLayer::resetLevel();
		m_fields->lastStep = m_gameState.m_currentProgress / fw::kProgressPerStep;

		bool restored = false;
		if (m_isPracticeMode && m_checkpointArray && m_checkpointArray->count() > 0) {
			if (auto cp = this->getLastCheckpoint()) {
				restored = fw::restoreCheckpoint(cp, m_gameState.m_currentProgress);
			}
		}
		if (!restored) fw::resetAttempt();

		if (fw::sweep.active) {
			if (m_isPracticeMode) {
				fw::stopSweep();
				fw::announce("Sweep cancelled: turn practice mode off.");
			} else if (!fw::sweepPrepareNext()) {
				fw::finishSweep();
			}
		}
	}

	void postUpdate(float dt) {
		PlayLayer::postUpdate(dt);

		int step = m_gameState.m_currentProgress / fw::kProgressPerStep;
		if (step >= m_fields->lastStep) {
			m_fields->stepAcc += step - m_fields->lastStep;
		}
		m_fields->lastStep = step;
		m_fields->timeAcc += dt;

		if (m_fields->timeAcc >= 0.5f) {
			fw::measuredTps = m_fields->stepAcc / m_fields->timeAcc;
			m_fields->stepAcc = 0;
			m_fields->timeAcc = 0.f;
		}

		fw::currentStep = step;
		if (m_fields->label) {
			m_fields->label->setString(
				fmt::format(
					"[{}] Step: {}  TPS: {:.0f}",
					fw::modeName(), step, fw::measuredTps
				).c_str()
			);
		}
		if (m_fields->resultLabel) {
			m_fields->resultLabel->setString(fw::resultText.c_str());
		}

		// sweep: the test is passed once the target point is reached alive
		if (fw::sweep.active && fw::sweep.awaiting && fw::replayActive) {
			bool dead = m_player1 && m_player1->m_isDead;
			if (!dead && m_gameState.m_currentProgress >= fw::sweep.targetEnd) {
				fw::sweepFinishTest(true);
				this->resetLevel();
			}
		}
	}
};

class $modify(FWPauseLayer, PauseLayer) {
	CCMenuItemSpriteExtra* makeButton(char const* text, SEL_MenuHandler cb, float y) {
		auto sprite = ButtonSprite::create(text);
		sprite->setScale(0.6f);
		auto button = CCMenuItemSpriteExtra::create(sprite, this, cb);
		button->setPosition({ 0.f, y });
		return button;
	}

	void customSetup() {
		PauseLayer::customSetup();

		auto menu = CCMenu::create();
		menu->setID("frame-windows-menu"_spr);
		menu->setPosition({ 60.f, 25.f });

		menu->addChild(this->makeButton("Frame Windows", menu_selector(FWPauseLayer::onInfo), 0.f));
		menu->addChild(this->makeButton("Record", menu_selector(FWPauseLayer::onRecord), 24.f));
		menu->addChild(this->makeButton("Replay", menu_selector(FWPauseLayer::onReplay), 48.f));
		menu->addChild(this->makeButton("Take over", menu_selector(FWPauseLayer::onTakeOver), 72.f));
		menu->addChild(this->makeButton("Off", menu_selector(FWPauseLayer::onOff), 96.f));
		menu->addChild(this->makeButton("Save", menu_selector(FWPauseLayer::onSave), 120.f));
		menu->addChild(this->makeButton("Load", menu_selector(FWPauseLayer::onLoad), 144.f));
		menu->addChild(this->makeButton("Sweep", menu_selector(FWPauseLayer::onSweep), 168.f));
		this->addChild(menu);
	}

	void onInfo(CCObject*) {
		auto text = fmt::format(
			"Mode: {}\nStep: {}\nTPS: {:.0f}\nClicks this attempt: {}\nMacro events: {}\nMacro TPS: {:.0f}{}\nLast replay: {}",
			fw::modeName(), fw::currentStep, fw::measuredTps, fw::clickCount,
			fw::macro.size(), fw::macroTps,
			(fw::mode == fw::Mode::Replay && fw::macroTps > 0.f &&
				std::fabs(fw::macroTps - fw::measuredTps) > 1.5f)
				? "\nWARNING: TPS differs from macro!" : "",
			fw::resultText.empty() ? "none yet" : fw::resultText
		);
		fw::announce(text.c_str());
	}

	void onRecord(CCObject*) {
		if (fw::sweep.active) { fw::announce("A sweep is running. Press Sweep to stop it first."); return; }
		fw::mode = fw::Mode::Record;
		fw::resultText.clear();
		fw::announce(
			"Record mode. Press Restart to start a NEW recording. "
			"Use practice mode with checkpoints: a restart without a checkpoint clears the macro."
		);
	}

	void onReplay(CCObject*) {
		if (fw::sweep.active) { fw::announce("A sweep is running. Press Sweep to stop it first."); return; }
		if (fw::macro.empty()) {
			fw::announce("No macro recorded yet.");
			return;
		}
		fw::mode = fw::Mode::Replay;
		fw::resultText.clear();
		fw::announce(
			"Replay mode. Press Restart to play the macro. "
			"In practice mode you can place checkpoints during playback and use Take over."
		);
	}

	void onTakeOver(CCObject*) {
		if (fw::mode != fw::Mode::Replay || !fw::replayActive || fw::sweep.active) {
			fw::announce("Take over works only during a normal replay.");
			return;
		}
		if (fw::replayIndex < fw::macro.size()) {
			fw::macro.erase(fw::macro.begin() + fw::replayIndex, fw::macro.end());
		}
		fw::mode = fw::Mode::Record;
		fw::replayActive = false;
		fw::deathReported = false;
		fw::pendingRelease = fw::anyHeld();
		fw::resultText.clear();
		auto text = fmt::format(
			"Recording continues from step {}. Close the menu and play.",
			fw::currentStep
		);
		fw::announce(text.c_str());
	}

	void onSave(CCObject*) {
		auto text = fw::saveMacro();
		log::info("FW save: {}", text);
		fw::announce(text.c_str());
	}

	void onLoad(CCObject*) {
		if (fw::sweep.active) { fw::announce("A sweep is running. Press Sweep to stop it first."); return; }
		auto text = fw::loadMacro();
		log::info("FW load: {}", text);
		fw::announce(text.c_str());
	}

	void onSweep(CCObject*) {
		if (fw::sweep.active) {
			fw::stopSweep();
			fw::resultText = "Sweep stopped.";
			fw::announce("Sweep stopped. The original macro was restored.");
			return;
		}
		if (fw::macro.empty()) {
			fw::announce("No macro. Record or Load one first.");
			return;
		}
		auto pl = PlayLayer::get();
		if (pl && pl->m_isPracticeMode) {
			fw::announce("Turn practice mode off first.");
			return;
		}
		// start from the next input of a running replay, otherwise from the first one
		size_t first = 0;
		if (fw::mode == fw::Mode::Replay && fw::replayActive) {
			first = std::min(fw::replayIndex, fw::macro.size() - 1);
		}
		int tests = fw::startSweep(first);
		auto text = fmt::format(
			"Sweep armed: inputs #{}.., {} tests. Close the menu and press Restart. "
			"Press Sweep again to stop.",
			first, tests
		);
		fw::announce(text.c_str());
	}

	void onOff(CCObject*) {
		if (fw::sweep.active) { fw::announce("A sweep is running. Press Sweep to stop it first."); return; }
		fw::mode = fw::Mode::Off;
		fw::announce("Mode off.");
	}
};
