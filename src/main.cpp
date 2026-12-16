#include <Geode/Geode.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>

#include <array>
#include <cmath>
#include <unordered_map>
#include <vector>

using namespace geode::prelude;

namespace fw {
	// In GD 2.2091 the progress counter was measured to grow by 2 per physics step.
	inline constexpr int kProgressPerStep = 2;
	// Tuning knob: inject recorded inputs this many raw units earlier/later.
	inline constexpr int kReplayLead = 0;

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
	inline bool injecting = false;
	inline int depth = 0;
	inline float macroTps = 0.f;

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

	inline void resetAttempt() {
		replayIndex = 0;
		held1.fill(false);
		held2.fill(false);
		clickCount = 0;
		lastClickStep = -1;
		if (mode == Mode::Record) macro.clear();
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
		replayIndex = 0;
		if (mode == Mode::Record) {
			if (macro.size() > s.macroSize) {
				macro.erase(macro.begin() + s.macroSize, macro.end());
			}
			held1 = s.held1;
			held2 = s.held2;
		}
		log::info("FW checkpoint restored: raw={} macroEvents={}", rawNow, macro.size());
		return true;
	}

	inline void recordInput(int raw, int button, bool down, bool p1) {
		if (button < 0 || button >= 8) return;
		auto& held = p1 ? held1 : held2;
		// skip stray releases (e.g. the one at attempt start)
		if (!down && !held[button]) return;
		held[button] = down;
		macro.push_back({ raw, button, down, p1 });
		macroTps = measuredTps;
	}

	inline void announce(char const* text) {
		FLAlertLayer::create("Frame Windows", text, "OK")->show();
	}
}

class $modify(FWBaseGameLayer, GJBaseGameLayer) {
	void processCommands(float dt, bool a, bool b) {
		if (fw::mode == fw::Mode::Replay && PlayLayer::get()) {
			int progress = m_gameState.m_currentProgress;
			while (
				fw::replayIndex < fw::macro.size() &&
				fw::macro[fw::replayIndex].raw <= progress + fw::kReplayLead
			) {
				auto const e = fw::macro[fw::replayIndex++];
				fw::injecting = true;
				this->handleButton(e.down, e.button, e.player1);
				fw::injecting = false;
			}
		}
		GJBaseGameLayer::processCommands(dt, a, b);
	}

	void handleButton(bool down, int button, bool isPlayer1) {
		// while replaying, ignore real touches
		if (fw::mode == fw::Mode::Replay && !fw::injecting) return;

		int raw = m_gameState.m_currentProgress;
		int step = raw / fw::kProgressPerStep;
		fw::depth++;
		log::info(
			"FW input: {} button={} p1={} raw={} step={} depth={}{}{}",
			down ? "down" : "up", button, isPlayer1, raw, step, fw::depth,
			(raw % fw::kProgressPerStep != 0) ? " ODD" : "",
			fw::injecting ? " (replay)" : ""
		);

		GJBaseGameLayer::handleButton(down, button, isPlayer1);
		fw::depth--;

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

		fw::checkpoints.clear();
		fw::resetAttempt();
	}

	CheckpointObject* createCheckpoint() {
		auto cp = PlayLayer::createCheckpoint();
		if (cp) {
			int raw = m_gameState.m_currentProgress;
			fw::checkpoints[cp] = { fw::macro.size(), raw, fw::held1, fw::held2 };
			log::info("FW checkpoint created: raw={} macroEvents={}", raw, fw::macro.size());
		}
		return cp;
	}

	void resetLevel() {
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
		menu->addChild(this->makeButton("Off", menu_selector(FWPauseLayer::onOff), 72.f));
		this->addChild(menu);
	}

	void onInfo(CCObject*) {
		auto text = fmt::format(
			"Mode: {}\nStep: {}\nTPS: {:.0f}\nClicks this attempt: {}\nMacro events: {}\nMacro TPS: {:.0f}{}",
			fw::modeName(), fw::currentStep, fw::measuredTps, fw::clickCount,
			fw::macro.size(), fw::macroTps,
			(fw::mode == fw::Mode::Replay && fw::macroTps > 0.f &&
				std::fabs(fw::macroTps - fw::measuredTps) > 1.5f)
				? "\nWARNING: TPS differs from macro!" : ""
		);
		fw::announce(text.c_str());
	}

	void onRecord(CCObject*) {
		fw::mode = fw::Mode::Record;
		fw::announce("Record mode. Press Restart to start recording a new attempt. Practice mode is supported.");
	}

	void onReplay(CCObject*) {
		if (fw::macro.empty()) {
			fw::announce("No macro recorded yet.");
			return;
		}
		fw::mode = fw::Mode::Replay;
		fw::announce("Replay mode. Turn practice mode off and press Restart to play the macro.");
	}

	void onOff(CCObject*) {
		fw::mode = fw::Mode::Off;
		fw::announce("Mode off.");
	}
};
