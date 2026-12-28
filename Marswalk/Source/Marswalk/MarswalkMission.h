// Marswalk mission: helmet HUD, suit, sampling, the solar-storm call and the debrief.
//
// One EVA, start to finish:
//   brief  -> ENTER opens the airlock
//   eva    -> follow the visor line, hold E at each stake to drill a sample (30 mission minutes), F to photograph
//             the outcrop; oxygen drains with effort; after the second sample a solar storm arrives and the walker
//             decides: turn back now, or stay for more science and take the dose
//   debrief-> back at the habitat (or out of oxygen): samples, time, dose against the limit, oxygen left, score
//
// Keys: WASD walk | Shift push pace | E sample | F photo | M habitat plan | L data layer | K storm drill | R restart.
// Every number comes from data/site (built by tools/*.py from NASA data); the suit rules in the .cpp are assumptions.
// Runs in every game world (PIE, -game, packaged). A new world (R / RestartLevel) gets a fresh subsystem = fresh mission.
#pragma once

#include "CoreMinimal.h"
#include "Subsystems/WorldSubsystem.h"
#include "MarswalkMission.generated.h"

class UUserWidget;
class UWidget;
class USoundBase;
class UAudioComponent;
class UMaterialParameterCollection;

UCLASS()
class UMarswalkMission : public UTickableWorldSubsystem
{
	GENERATED_BODY()

public:
	virtual bool DoesSupportWorldType(const EWorldType::Type WorldType) const override;
	virtual void OnWorldBeginPlay(UWorld& InWorld) override;
	virtual void Tick(float DeltaTime) override;
	virtual TStatId GetStatId() const override { RETURN_QUICK_DECLARE_CYCLE_STAT(UMarswalkMission, STATGROUP_Tickables); }

	// Keys and HUD buttons; also reachable from outside through the file <MARSWALK_JOBS>/key (tools/queue_server.py).
	void Press(const FString& K);

private:
	void Step(float Dt);
	void SetStorm(bool bOn);
	void Finish(const FString& Failed = FString());
	FString Debrief(double Hour) const;
	void PollJobs(float Dt);

	UWidget* W(const TCHAR* Name) const;
	void Text(const TCHAR* Name, const FString& S) const;
	void Show(const TCHAR* Name, bool bOn) const;
	void Bar(const TCHAR* Name, double Frac, const FLinearColor* Color = nullptr) const;
	void Play(FName Name, float Volume = 1.f, float Pitch = 1.f);
	void Loop(FName Name, bool bOn, float Volume = 1.f, float Pitch = 1.f);
	void Say(const FString& S, double Seconds = 5.0);

	bool bReady = false;
	FString State = TEXT("brief");
	int32 Layer = 0;
	bool bStorm = false, bPlan = false;
	double T = 0.0;                          // mission seconds since the airlock opened
	double Dose = 0.0, O2 = 1.0, Walked = 0.0;
	TSet<int32> Samples, Photos;
	double Drill = 0.0;                      // 0..1 progress of the current core
	bool bLeftHome = false;
	FString Failed, Note;
	double NoteUntil = 0.0;
	bool bHaveLast = false;
	FVector Last = FVector::ZeroVector;
	double Stride = 0.0, Effort = 0.6;
	TSet<FString> Once, Held;                // one-frame presses from HUD buttons; buttons down last frame
	bool bFree = false;                      // Tab frees the mouse cursor during the walk
	int32 Cursor = -1;                       // -1 unknown, else 0/1
	double Grade = 0.0, Phase = 0.0, Sway = 0.0, LeanP = 0.0, LeanR = 0.0;
	float JobAcc = 0.f;
	FString JobDir;

	UPROPERTY() TObjectPtr<UUserWidget> Widget;
	UPROPERTY() TObjectPtr<UMaterialParameterCollection> Mpc;
	UPROPERTY() TMap<FName, TObjectPtr<USoundBase>> Snd;
	UPROPERTY() TMap<FName, TObjectPtr<UAudioComponent>> Loops;
	UPROPERTY() TObjectPtr<AActor> Sun;
	UPROPERTY() TObjectPtr<AActor> Manager;
	UPROPERTY() TArray<TObjectPtr<AActor>> PlanOnly;
	UPROPERTY() TArray<TObjectPtr<AActor>> Labels;
};
