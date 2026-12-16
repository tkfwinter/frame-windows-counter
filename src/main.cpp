#include <Geode/Geode.hpp>
#include <Geode/modify/PauseLayer.hpp>

using namespace geode::prelude;

class $modify(FWPauseLayer, PauseLayer) {
	void customSetup() {
		PauseLayer::customSetup();

		auto winSize = CCDirector::sharedDirector()->getWinSize();

		auto sprite = ButtonSprite::create("Frame Windows");
		auto button = CCMenuItemSpriteExtra::create(
			sprite,
			this,
			menu_selector(FWPauseLayer::onFrameWindows)
		);
		button->setID("frame-windows-button"_spr);

		auto menu = CCMenu::create();
		menu->setID("frame-windows-menu"_spr);
		menu->setPosition({ winSize.width - 80.f, 30.f });
		menu->addChild(button);
		this->addChild(menu);
	}

	void onFrameWindows(CCObject*) {
		FLAlertLayer::create(
			"Frame Windows",
			"Mod is loaded. Menu coming soon.",
			"OK"
		)->show();
	}
};
