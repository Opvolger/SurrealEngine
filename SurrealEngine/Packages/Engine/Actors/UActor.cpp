
#include "Precomp.h"
#include "UActor.h"
#include "Packages/Core/UClass.h"
#include "Packages/Engine/UViewport.h"
#include "Packages/Engine/Actors/USpawnNotify.h"
#include "Packages/Engine/Actors/Info/ULevelInfo.h"
#include "Packages/Engine/Actors/Info/UGameInfo.h"
#include "Packages/Engine/Actors/Pawn/UPlayerPawn.h"
#include "Packages/Engine/Resources/Level/ULevel.h"
#include "Packages/Engine/Resources/Level/UModel.h"
#include "Packages/Engine/Subsystems/USurrealAudioDevice.h"
#include "Utils/Logger.h"
#include "Engine.h"
#include "VM/ScriptCall.h"
#include "VM/Frame.h"

UActor* UActor::Spawn(UClass* SpawnClass, std::optional<UActor*> SpawnOwner, std::optional<NameString> SpawnTag, std::optional<vec3> SpawnLocation, std::optional<Rotator> SpawnRotation, bool remoteOwned)
{
	if (!SpawnClass || SpawnClass->ClsFlags & ClassFlags::Abstract)
	{
		LogMessage("Could not spawn class: " + (SpawnClass ? SpawnClass->Name.ToString() : std::string("null")));
		return nullptr;
	}

	vec3 location = SpawnLocation ? *SpawnLocation : Location();
	Rotator rotation = SpawnRotation ? *SpawnRotation : Rotation();

	float radius = SpawnClass->GetDefaultObject<UActor>()->CollisionRadius();
	float height = SpawnClass->GetDefaultObject<UActor>()->CollisionHeight();
	bool bCollideWorld = SpawnClass->GetDefaultObject<UActor>()->bCollideWorld();
	bool bCollideWhenPlacing = SpawnClass->GetDefaultObject<UActor>()->bCollideWhenPlacing();
	if (!remoteOwned && (bCollideWorld || bCollideWhenPlacing))
	{
		auto result = CheckLocation(location, radius, height, bCollideWorld || bCollideWhenPlacing);
		if (!result.first)
		{
			LogMessage("Could not find usable location when trying to spawn: " + SpawnClass->Name.ToString());
			return nullptr;
		}
		location = result.second;
	}

	// To do: package needs to be grabbed from outer, or the "transient package" if it is None, a virtual package for runtime objects
	// To do: find unique new name in the package
	static std::map<NameString, int> nextIndex;
	NameString name = SpawnClass->Name.ToString() + std::to_string(nextIndex[SpawnClass->Name]++);
	UActor* actor = UObject::Cast<UActor>(engine->LevelPackage->NewObject(name, UObject::Cast<UClass>(SpawnClass), ObjectFlags::Transient, true));

	actor->Outer() = XLevel()->Outer();
	actor->XLevel() = XLevel();
	actor->Level() = Level();
	actor->Tag() = (SpawnTag && !SpawnTag->IsNone()) ? *SpawnTag : SpawnClass->Name;
	actor->bTicked() = bTicked(); // To do: should it tick in the same world tick it was spawned in or wait until the next one?
	actor->Instigator() = Instigator();
	actor->Brush() = nullptr;
	actor->Location() = location;
	actor->OldLocation() = location;
	actor->Rotation() = rotation;
	actor->Region().Zone = actor->Level();
	actor->Index = (int)XLevel()->Actors.size();
	XLevel()->Actors.push_back(actor);
	XLevel()->Collision.AddToCollision(actor);

	actor->SetOwner(SpawnOwner.has_value() && SpawnOwner.value() ? *SpawnOwner : nullptr);

	// Like UE1's SpawnActor with bRemoteOwned: on a network client the copy of a server actor is the server's proxy
	// from the start. Without this the spawn events below ran as ROLE_Authority, so non-simulated script ran on the
	// client too: a weapon of another player ran Inventory's state Pickup (BecomePickup made it visible, floating
	// next to its owner), pawns ran their server-only PostBeginPlay, and so on.
	if (remoteOwned && actor->RemoteRole() != ROLE_None)
		std::swap(actor->Role(), actor->RemoteRole());

	if (Level()->bBegunPlay())
	{
		CallEvent(actor, EventName::Spawned);
		CallEvent(actor, EventName::PreBeginPlay);
		CallEvent(actor, EventName::BeginPlay);

		if (actor->bDeleteMe())
		{
			//LogMessage("Object destroyed itself during Spawn!");
			return nullptr;
		}

		// To do: we need to call EventName::EncroachingOn events here?

		actor->InitActorZone();

		CallEvent(actor, EventName::PostBeginPlay);
		CallEvent(actor, EventName::SetInitialState);
		if (engine->LaunchInfo.IsDeusEx())
			CallEvent(actor, "PostPostBeginPlay");

		actor->InitBase();

		if (engine->LaunchInfo.ue1Version >= 400)
		{
			static bool spawnNotificationLocked = false;
			if (!spawnNotificationLocked)
			{
				struct NotificationLockGuard
				{
					NotificationLockGuard() { spawnNotificationLocked = true; }
					~NotificationLockGuard() { spawnNotificationLocked = false; }
				} lockGuard;

				for (USpawnNotify* notifyObj = Level()->SpawnNotify(); notifyObj != nullptr; notifyObj = notifyObj->Next())
				{
					UClass* cls = notifyObj->ActorClass();
					if (cls && actor->IsA(cls->Name))
						actor = UObject::Cast<UGameInfo>(CallEvent(notifyObj, EventName::SpawnNotification, { ExpressionValue::ObjectValue(actor) }).ToObject());
				}
			}
		}
	}

	return actor;
}

bool UActor::Destroy()
{
	//engine->LogMessage("UActor.Destroy(" + Class->FriendlyName.ToString() + ")");

	if (bStatic() || bNoDelete())
		return false;
	if (bDeleteMe())
		return true;

	bDeleteMe() = true;

	// Run the current state's EndState so that whatever the state started (a screen tint, a display
	// change) is undone. The state itself is kept: script such as Razor2 calls a state function after
	// destroying its actor. The call is composed here instead of using CallEvent, because CallEvent
	// passes only Destroyed to an actor already marked deleted, so a plain CallEvent would do nothing.
	if (!GetStateName().IsNone() && IsEventEnabled(EventName::EndState) && Level()->bBegunPlay())
	{
		UFunction* endState = FindEventFunction(this, ToNameString(EventName::EndState));
		if (endState && !SkipOnSimulatedProxy(this, endState)) // a network client runs only simulated functions of a copy
		{
			try
			{
				Frame::Call(endState, this, ArrayView<ExpressionValue>());
			}
			catch (const std::exception& e)
			{
				LogMessage("Script error: EndState of " + Name.ToString() + " threw while it was destroyed: " + e.what());
			}
			catch (...)
			{
				LogMessage("Script error: EndState of " + Name.ToString() + " threw an unknown error while it was destroyed");
			}
		}
	}

	SetBase(nullptr, true);

	engine->audiodev->ActorDestroyed(this);

	ULevel* level = XLevel();

	RemoveFromBspNode();
	level->Collision.RemoveFromCollision(this);

	CallEvent(this, EventName::Destroyed);

	if (engine->LaunchInfo.IsUnrealTournament_469())
	{
		for (const auto actor : Touching_UT469())
			if (actor)
				UnTouch(actor);
	}
	else
	{
		for (const auto actor : Touching())
			if (actor)
				UnTouch(actor);
	}


	SetOwner(nullptr);

	// A network client writes replicated Owner/Base values straight into the actors, which can leave these lists
	// holding an actor that no longer points back at us. Drop it ourselves if the call didn't, or this never ends.
	while (!ChildActors.empty())
	{
		UActor* child = ChildActors.back();
		child->SetOwner(nullptr);
		if (!ChildActors.empty() && ChildActors.back() == child)
			ChildActors.pop_back();
	}
	while (!BasedActors.empty())
	{
		UActor* based = BasedActors.back();
		based->SetBase(nullptr, true);
		if (!BasedActors.empty() && BasedActors.back() == based)
			BasedActors.pop_back();
	}

	if (Index == -1)
		throw std::runtime_error("Actor index was never set!");
	level->Actors[Index] = nullptr;

	return true;
}

void UActor::Tick(float elapsed)
{
	if (engine->LaunchInfo.IsDeusEx())
	{
		DistanceFromPlayer() = length(engine->viewport->Actor()->Location() - Location());
		AICheckStartedEvents();
	}

	TickAnimation(elapsed);
	if (engine->LaunchInfo.IsDeusEx())
		TickBlendAnimation(elapsed);

	if (Role() >= ROLE_SimulatedProxy && IsEventEnabled(EventName::Tick))
	{
		CallEvent(this, EventName::Tick, { ExpressionValue::FloatValue(elapsed) });
	}

	if (StateFrame)
	{
		LatentRunState latentState = StateFrame->GetLatentState();
		if (latentState == LatentRunState::Sleep)
		{
			SleepTimeLeft = std::max(SleepTimeLeft - elapsed, 0.0f);
			if (SleepTimeLeft == 0.0f)
				StateFrame->SetLatentState(LatentRunState::Continue);
		}
		else if (latentState == LatentRunState::FinishInterpolation)
		{
			if (!bInterpolating())
				StateFrame->SetLatentState(LatentRunState::Continue);
		}

		// Like UE1, state code only runs where the actor is authoritative, or in a "simulated state" on a
		// network client. Without this a replicated weapon runs Inventory.Pickup's state code on the client
		// (it entered that state while it was being spawned) and BecomePickup() turns it back into the
		// pickup mesh, drawn huge in front of the camera.
		UState* state = UObject::TryCast<UState>(StateFrame->GetFunc());
		bool runStateCode = Role() == ROLE_Authority || (Role() >= ROLE_SimulatedProxy && state && AllFlags(state->StateFlags, ScriptStateFlags::Simulated));
		if (runStateCode && StateFrame->GetLatentState() == LatentRunState::Continue)
		{
			StateFrame->Tick();
		}
	}

	// SE_DEBUG_FREEZECLASS=RocketMk2,UT_Grenade: actors of these classes skip their physics, so they hang where they
	// were spawned and can be looked at (debugging how a fast projectile is drawn).
	static const std::string freezeClasses = std::getenv("SE_DEBUG_FREEZECLASS") ? std::string(",") + std::getenv("SE_DEBUG_FREEZECLASS") + "," : std::string();
	bool frozenForDebug = !freezeClasses.empty() && freezeClasses.find("," + Class->Name.ToString() + ",") != std::string::npos;

	// See autonomousPhysicsLastTick: the script already runs the physics for a client's own pawn.
	if (!(Role() == ROLE_AutonomousProxy && autonomousPhysicsLastTick) && !frozenForDebug)
		TickPhysics(elapsed);

	if (TimerRate() > 0.0f) // Role() == ROLE_Authority && RemoteRole() == ROLE_AutonomousProxy
	{
		// Like UE1: Timer is called at most once per tick; intervals that passed in a long frame are dropped.
		// Calling it once per missed interval makes a slow frame slower still (e.g. a SmokeGenerator then
		// spawns a puff for every interval, thousands of puffs at a low frame rate).
		TimerCounter() += elapsed;
		if (TimerCounter() >= TimerRate())
		{
			float ticksPassed = std::floor(TimerCounter() / TimerRate());
			TimerCounter() -= TimerRate() * ticksPassed;
			if (!bTimerLoop())
				TimerRate() = 0.0f;
			CallEvent(this, EventName::Timer);
		}
	}
}

bool UActor::Move(const vec3& delta)
{
	return TryMove(delta).Fraction == 1.0f;
}

bool UActor::MoveSmooth(const vec3& delta)
{
	CollisionHit hit = TryMoveSmooth(delta);
	return hit.Fraction != 1.0f;
}

void UActor::MakeNoise(float loudness)
{
	UPawn* noisePawn = UObject::Cast<UPawn>(Instigator());

	if (!noisePawn || Level()->NetMode() == NM_Client)
		return;

	float currentTime = Level()->TimeSeconds();
	vec3 delta1 = noisePawn->noise1spot() - Location();
	vec3 delta2 = noisePawn->noise2spot() - Location();
	if ((noisePawn->noise1time() > currentTime - 0.2f && dot(delta1, delta1) < 2500.0f && noisePawn->noise1loudness() >= 0.9f * loudness) ||
		(noisePawn->noise2time() > currentTime - 0.2f && dot(delta2, delta2) < 2500.0f && noisePawn->noise2loudness() >= 0.9f * loudness))
	{
		return;
	}

	if (noisePawn->noise1time() < currentTime - 0.18f)
	{
		noisePawn->noise1time() = currentTime;
		noisePawn->noise1spot() = Location();
		noisePawn->noise1loudness() = loudness;
	}
	else if (noisePawn->noise2time() < currentTime - 0.18f)
	{
		noisePawn->noise2time() = currentTime;
		noisePawn->noise2spot() = Location();
		noisePawn->noise2loudness() = loudness;
	}
	else if (dot(delta1, delta1) < 2500.0f)
	{
		noisePawn->noise1time() = currentTime;
		noisePawn->noise1spot() = Location();
		noisePawn->noise1loudness() = loudness;
	}
	else if (noisePawn->noise2loudness() <= loudness)
	{
		noisePawn->noise2time() = currentTime;
		noisePawn->noise2spot() = Location();
		noisePawn->noise2loudness() = loudness;
	}

	for (UPawn* pawn = Level()->PawnList(); pawn != nullptr; pawn = pawn->nextPawn())
	{
		if (pawn != noisePawn && pawn->CanHearNoise(this, loudness))
		{
			CallEvent(pawn, EventName::HearNoise, { ExpressionValue::FloatValue(loudness), ExpressionValue::ObjectValue(this) });
		}
	}
}

bool UActor::PlayerCanSeeMe()
{
	for (UPawn* pawn = Level()->PawnList(); pawn != nullptr; pawn = pawn->nextPawn())
	{
		if (pawn == this)
			continue;

		vec3 L = Location() - pawn->Location();
		float dist2 = dot(L, L);

		// Too far away
		if (dist2 > 500 * 500)
			continue;

		// Without behind view the pawn can only see in a 75 degree cone in front of them
		if (!pawn->bBehindView())
		{
			vec3 viewDirection = Coords::Rotation(pawn->ViewRotation()).XAxis;
			if (dot(viewDirection, L) < 0.2588190451f * dist2)
				continue;
		}

		// Try check for line of sight
		vec3 eyePos = pawn->Location();
		eyePos.z += pawn->BaseEyeHeight();
		if (pawn->FastTrace(Location(), eyePos))
			return true;
	}
	return false;
}

UTexture* UActor::CreateTextureFromScreenShot(UViewport* vport)
{
	LogUnimplemented("Actor.CreateTextureFromScreenShot");
	return nullptr;
}

UTexture* UActor::CreateTextureFromBMP(const std::string& name, const std::string& filename)
{
	LogUnimplemented("Actor.CreateTextureFromBMP");
	return nullptr;
}

bool UActor::SaveObjectAsFile(const std::string& dir, UObject* object)
{
	LogUnimplemented("Actor.SaveObjectAsFile");
	return false;
}

bool UActor::LoadObjectAsFile(const std::string& dir, UObject* object)
{
	LogUnimplemented("Actor.LoadObjectAsFile");
	return false;
}

bool UActor::SaveGameSaveInfo(const std::string& dir, UObject* object)
{
	LogUnimplemented("Actor.SaveGameSaveInfo");
	return false;
}

bool UActor::LoadGameSaveInfo(const std::string& dir, UObject* object)
{
	LogUnimplemented("Actor.LoadGameSaveInfo");
	return false;
}

bool UActor::IsOSVer2kOrXP()
{
	return true;
}

void UActor::AIClearEvent(const NameString& eventName)
{
	for (auto it = AI.Events.begin(); it != AI.Events.end();)
	{
		const StartedAIEvent& e = *it;
		if (e.Name == eventName)
		{
			it = AI.Events.erase(it);
			break;
		}
		else
		{
			++it;
		}
	}
}

void UActor::AIClearEventCallback(const NameString& eventName)
{
	for (auto it = AI.Callbacks.begin(); it != AI.Callbacks.end(); ++it)
	{
		const AICallback& cb = *it;
		if (cb.Name == eventName)
		{
			AI.Callbacks.erase(it);
			break;
		}
	}
}

void UActor::AISetEventCallback(const NameString& eventName, const NameString& callback, std::optional<NameString> scoreCallback, std::optional<bool> bCheckVisibility, std::optional<bool> bCheckDir, std::optional<bool> bCheckCylinder, std::optional<bool> bCheckLOS)
{
	AIClearEventCallback(eventName);

	AICallback cb;
	cb.Name = eventName;
	cb.Callback = callback;
	cb.ScoreCallback = scoreCallback;
	cb.bCheckVisibility = bCheckVisibility;
	cb.bCheckDir = bCheckDir;
	cb.bCheckCylinder = bCheckCylinder;
	cb.bCheckLOS = bCheckLOS;
	AI.Callbacks.push_back(std::move(cb));
}

void UActor::AIStartEvent(const NameString& eventName, EAIEventType eventType, std::optional<float> Value, std::optional<float> Radius)
{
	for (auto it = AI.Events.begin(); it != AI.Events.end(); ++it)
	{
		StartedAIEvent& e = *it;
		if (e.Name == eventName && e.Type == eventType)
		{
			e.Value = Value;
			e.Radius = Radius;
			return;
		}
	}

	StartedAIEvent e;
	e.Name = eventName;
	e.Type = eventType;
	e.Value = Value;
	e.Radius = Radius;
	AI.Events.push_back(std::move(e));
}

void UActor::AIEndEvent(const NameString& eventName, EAIEventType eventType)
{
	for (auto it = AI.Events.begin(); it != AI.Events.end(); ++it)
	{
		const StartedAIEvent& e = *it;
		if (e.Name == eventName && e.Type == eventType)
		{
			AI.Events.erase(it);
			break;
		}
	}
}

void UActor::AICheckStartedEvents()
{
	for (auto& e : AI.Events)
	{
		// To do: find actors in radius, calculate a score for each and then use the score callback to filter
		// check if best actor changes and send event to new actor if so?
		// what is the difference between visual and audio event types?
	}
}

void UActor::AISendEvent(const NameString& eventName, EAIEventType eventType, std::optional<float> Value, std::optional<float> Radius)
{
	// To do: find actors in radius, calculate a score for each and then use the score callback to filter
	// call the callback for the actor with the highest score
	// what is the difference between visual and audio event types?
	LogUnimplemented("Actor.AISendEvent");
}

float UActor::AIVisibility(std::optional<bool> bIncludeVelocity)
{
	// Only used for debugging
	LogUnimplemented("Actor.AIVisibility");
	return 0.0f;
}

float UActor::AIGetLightLevel(const vec3& Location)
{
	// Unused by script
	LogUnimplemented("Actor.AIGetLightLevel");
	return 1.0f;
}
