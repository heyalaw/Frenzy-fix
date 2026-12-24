// Frenzy Infighting: written from scratch. When a frenzy effect takes hold on an
// NPC, start a real fight between them and the NPCs around them.
// Keeps no save data: everything lives in memory.

#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"

#include <spdlog/sinks/basic_file_sink.h>

#include <chrono>
#include <cstdint>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace std::literals;

namespace
{
	constexpr float kRadius = 640.0f;  // 30 feet (1 foot is about 21.3 units)
	constexpr auto  kInterval = 500ms;
	constexpr int   kGraceTicks = 4;   // time allowed for the effect to take hold
	constexpr int   kMaxTicks = 240;   // two minutes

	struct Watch
	{
		int  ticks = 0;
		bool seenEffect = false;
		bool startedFight = false;
	};

	std::mutex                               g_lock;
	std::unordered_map<std::uint32_t, Watch> g_watched;
	bool                                     g_running = false;

	const char* NameOf(RE::Actor* a_actor)
	{
		const char* name = a_actor->GetDisplayFullName();
		return name && *name ? name : "<unnamed>";
	}

	bool IsFrenzyEffect(const RE::EffectSetting* a_effect)
	{
		return a_effect && (a_effect->HasArchetype(RE::EffectSetting::Archetype::kFrenzy) ||
							   a_effect->HasKeywordString("MagicInfluenceFrenzy"));
	}

	// False when the spell was resisted, blocked by its conditions, or has ended.
	bool IsFrenzied(RE::Actor* a_actor)
	{
		auto* magicTarget = a_actor->AsMagicTarget();
		auto* effects = magicTarget ? magicTarget->GetActiveEffectList() : nullptr;
		if (!effects) {
			return false;
		}
		for (auto* effect : *effects) {
			if (effect && effect->flags.none(RE::ActiveEffect::Flag::kInactive, RE::ActiveEffect::Flag::kDispelled) &&
				IsFrenzyEffect(effect->GetBaseObject())) {
				return true;
			}
		}
		return false;
	}

	bool IsOnPlayersSide(RE::Actor* a_actor)
	{
		if (a_actor->IsPlayerRef() || a_actor->IsPlayerTeammate()) {
			return true;
		}
		const auto commander = a_actor->GetCommandingActor();
		return commander && commander->IsPlayerRef();
	}

	bool CanFight(RE::Actor* a_actor)
	{
		return a_actor->Is3DLoaded() && !a_actor->IsDead() && !a_actor->IsDisabled() &&
		       !a_actor->IsDeleted() && !a_actor->IsChild() && !IsOnPlayersSide(a_actor);
	}

	bool StartCombat(RE::Actor* a_attacker, RE::Actor* a_victim)
	{
		auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
		if (!vm) {
			return false;
		}

		// PackHandle asks the script engine for the actor's own handle and binds it.
		RE::BSScript::Variable self;
		RE::BSScript::PackHandle(&self, a_attacker, static_cast<RE::VMTypeID>(RE::Actor::FORMTYPE));
		auto object = self.IsObject() ? self.GetObject() : nullptr;
		if (!object) {
			return false;
		}

		RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> callback;
		auto* args = RE::MakeFunctionArguments(static_cast<RE::Actor*>(a_victim));
		return vm->DispatchMethodCall(object, "StartCombat", args, callback);
	}

	bool IsFightingAnNPC(RE::Actor* a_actor)
	{
		if (!a_actor->IsInCombat()) {
			return false;
		}
		const auto opponent = a_actor->GetActorRuntimeData().currentCombatTarget.get();
		return opponent && !IsOnPlayersSide(opponent.get());
	}

	// Returns true if a fight was requested.
	bool StartInfighting(RE::Actor* a_frenzied, bool a_firstTime)
	{
		auto* processLists = RE::ProcessLists::GetSingleton();
		if (!processLists) {
			return false;
		}

		std::vector<RE::NiPointer<RE::Actor>> nearby;
		RE::Actor*                            closest = nullptr;
		float                                 closestDistance = kRadius * kRadius;
		const auto                            origin = a_frenzied->GetPosition();

		processLists->ForEachHighActor([&](RE::Actor* a_other) {
			if (a_other && a_other != a_frenzied && CanFight(a_other)) {
				const float distance = origin.GetSquaredDistance(a_other->GetPosition());
				if (distance <= kRadius * kRadius) {
					nearby.emplace_back(a_other);
					if (!closest || distance < closestDistance) {
						closest = a_other;
						closestDistance = distance;
					}
				}
			}
			return RE::BSContainer::ForEachResult::kContinue;
		});

		if (!closest) {
			return false;
		}

		const bool ok = StartCombat(a_frenzied, closest);
		SKSE::log::info("{} -> {}: {}", NameOf(a_frenzied), NameOf(closest), ok ? "fight requested" : "REQUEST FAILED");

		if (a_firstTime) {
			for (const auto& other : nearby) {
				if (!IsFightingAnNPC(other.get())) {
					const bool joined = StartCombat(other.get(), a_frenzied);
					SKSE::log::info("{} -> {}: {}", NameOf(other.get()), NameOf(a_frenzied), joined ? "fight requested" : "REQUEST FAILED");
				}
			}
		}
		return ok;
	}

	// Main thread only. Returns false once this actor no longer needs watching.
	bool Update(std::uint32_t a_handle, Watch& a_watch)
	{
		const auto actor = RE::Actor::LookupByHandle(a_handle);
		if (!actor || !CanFight(actor.get()) || ++a_watch.ticks > kMaxTicks) {
			return false;
		}
		if (!IsFrenzied(actor.get())) {
			if (a_watch.seenEffect) {
				return false;
			}
			if (a_watch.ticks < kGraceTicks) {
				return true;
			}
			SKSE::log::info("{}: frenzy did not take hold (resisted or blocked).", NameOf(actor.get()));
			return false;
		}
		if (!a_watch.seenEffect) {
			a_watch.seenEffect = true;
			SKSE::log::info("{}: frenzied.", NameOf(actor.get()));
		}
		// Try again every two seconds while they have nobody to fight.
		if (a_watch.ticks % 4 == 1 || !a_watch.startedFight) {
			if (!IsFightingAnNPC(actor.get()) && StartInfighting(actor.get(), !a_watch.startedFight)) {
				a_watch.startedFight = true;
			}
		}
		return true;
	}

	void Tick()
	{
		// Work on a copy so the lock is never held while calling into the game.
		std::unordered_map<std::uint32_t, Watch> current;
		{
			std::scoped_lock lock(g_lock);
			current.swap(g_watched);
		}
		auto* ui = RE::UI::GetSingleton();
		const bool paused = ui && ui->GameIsPaused();
		for (auto it = current.begin(); it != current.end();) {
			it = paused || Update(it->first, it->second) ? std::next(it) : current.erase(it);
		}
		std::scoped_lock lock(g_lock);
		for (const auto& [handle, watch] : current) {
			g_watched.insert_or_assign(handle, watch);
		}
	}

	void WatchActor(RE::Actor* a_actor)
	{
		const auto       handle = a_actor->GetHandle().native_handle();
		std::scoped_lock lock(g_lock);
		g_watched.try_emplace(handle);
		if (g_running) {
			return;
		}
		g_running = true;
		std::thread([] {
			for (;;) {
				std::this_thread::sleep_for(kInterval);
				SKSE::GetTaskInterface()->AddTask(Tick);
			}
		}).detach();
	}

	class EffectListener : public RE::BSTEventSink<RE::TESMagicEffectApplyEvent>
	{
	public:
		RE::BSEventNotifyControl ProcessEvent(const RE::TESMagicEffectApplyEvent* a_event,
			RE::BSTEventSource<RE::TESMagicEffectApplyEvent>*) override
		{
			if (a_event && a_event->target && IsFrenzyEffect(RE::TESForm::LookupByID<RE::EffectSetting>(a_event->magicEffect))) {
				auto* actor = a_event->target->As<RE::Actor>();
				if (actor && !actor->IsPlayerRef()) {
					WatchActor(actor);
				}
			}
			return RE::BSEventNotifyControl::kContinue;
		}
	};

	void SetUpLog()
	{
		auto path = SKSE::log::log_directory();
		if (!path) {
			return;
		}
		*path /= "FrenzyInfighting.log";
		auto log = std::make_shared<spdlog::logger>("global",
			std::make_shared<spdlog::sinks::basic_file_sink_mt>(path->string(), true));
		log->set_level(spdlog::level::info);
		log->flush_on(spdlog::level::info);
		spdlog::set_default_logger(std::move(log));
	}

	void OnMessage(SKSE::MessagingInterface::Message* a_message)
	{
		if (a_message->type == SKSE::MessagingInterface::kPreLoadGame) {
			std::scoped_lock lock(g_lock);
			g_watched.clear();
		} else if (a_message->type == SKSE::MessagingInterface::kDataLoaded) {
			static EffectListener listener;
			if (auto* events = RE::ScriptEventSourceHolder::GetSingleton()) {
				events->AddEventSink<RE::TESMagicEffectApplyEvent>(&listener);
				SKSE::log::info("Ready.");
			}
		}
	}
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
	SetUpLog();
	SKSE::Init(a_skse);
	SKSE::log::info("Frenzy Infighting 1.0.0, game {}", a_skse->RuntimeVersion().string());
	return SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
}
