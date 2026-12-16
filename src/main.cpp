#include <Geode/Geode.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>

using namespace geode::prelude;

namespace fw {
	// In GD 2.2091 the progress counter was measured to grow by 2 per physics step.
	inline constexpr int kProgressPerStep = 2;

	inline int clickCount = 0;
	inline int lastClickStep = -1;
	inline int currentStep = 0;
	inline float measuredTps = 0.f;
}

class $modify(FWBaseGameLayer, GJBaseGameLayer) {
	void handleButton(bool down, int button, bool isPlayer1) {
		GJBaseGameLayer::handleButton(down, button, isPlayer1);

		int raw = m_gameState.m_currentProgress;
		int step = raw / fw::kProgressPerStep;
		log::info(
			"FW input: {} button={} p1={} raw={} step={}{}",
			down ? "down" : "up", button, isPlayer1, raw, step,
			(raw % fw::kProgressPerStep != 0) ? " ODD" : ""
		);
		if (down) {
			fw::clickCount++;
			fw::lastClickStep = step;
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

		fw::clickCount = 0;
		fw::lastClickStep = -1;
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
				fmt::format("Step: {}  TPS: {:.0f}", step, fw::measuredTps).c_str()
			);
		}
	}
};

class $modify(FWPauseLayer, PauseLayer) {
	void customSetup() {
		PauseLayer::customSetup();

		auto sprite = ButtonSprite::create("Frame Windows");
		sprite->setScale(0.6f);
		auto button = CCMenuItemSpriteExtra::create(
			sprite,
			this,
			menu_selector(FWPauseLayer::onFrameWindows)
		);
		button->setID("frame-windows-button"_spr);

		auto menu = CCMenu::create();
		menu->setID("frame-windows-menu"_spr);
		menu->setPosition({ 60.f, 25.f });
		menu->addChild(button);
		this->addChild(menu);
	}

	void onFrameWindows(CCObject*) {
		auto text = fmt::format(
			"Step: {}\nMeasured TPS: {:.0f}\nClicks this attempt: {}\nLast click at step: {}",
			fw::currentStep, fw::measuredTps, fw::clickCount, fw::lastClickStep
		);
		FLAlertLayer::create("Frame Windows", text.c_str(), "OK")->show();
	}
};
