#include <Geode/Geode.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/utils/file.hpp>

#include <array>
#include <cmath>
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
		if (outer) {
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
			log::info("FW checkpoint created: raw={} macroPos={}", raw, macroSize);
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
			log::info(
				"FW death: raw={} mode={} replayIndex={} downs={}",
				raw, fw::modeName(), fw::replayIndex, fw::injectedDowns
			);
			fw::reportDeath(raw, "destroyPlayer");
		}
	}

	void levelComplete() {
		int raw = m_gameState.m_currentProgress;
		fw::reportComplete(raw);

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
		log::info(
			"FW resetLevel: raw={} dead={} mode={} replayIndex={} downs={} reported={} practice={}",
			rawBefore, dead, fw::modeName(), fw::replayIndex, fw::injectedDowns,
			fw::deathReported, m_isPracticeMode
		);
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
		fw::mode = fw::Mode::Record;
		fw::resultText.clear();
		fw::announce(
			"Record mode. Press Restart to start a NEW recording. "
			"Use practice mode with checkpoints: a restart without a checkpoint clears the macro."
		);
	}

	void onReplay(CCObject*) {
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
		if (fw::mode != fw::Mode::Replay || !fw::replayActive) {
			fw::announce("Take over works only during a replay.");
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
		auto text = fw::loadMacro();
		log::info("FW load: {}", text);
		fw::announce(text.c_str());
	}

	void onOff(CCObject*) {
		fw::mode = fw::Mode::Off;
		fw::announce("Mode off.");
	}
};
