#include "MarswalkMission.h"

#include "Blueprint/UserWidget.h"
#include "Blueprint/WidgetBlueprintLibrary.h"
#include "Blueprint/WidgetLayoutLibrary.h"
#include "Components/AudioComponent.h"
#include "Components/Button.h"
#include "Components/CanvasPanelSlot.h"
#include "Components/ProgressBar.h"
#include "Components/TextBlock.h"
#include "Engine/DirectionalLight.h"
#include "Engine/World.h"
#include "GameFramework/Character.h"
#include "GameFramework/CharacterMovementComponent.h"
#include "GameFramework/PlayerController.h"
#include "GameFramework/PlayerStart.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformFileManager.h"
#include "HAL/PlatformMisc.h"
#include "InputCoreTypes.h"
#include "Kismet/GameplayStatics.h"
#include "Kismet/KismetMaterialLibrary.h"
#include "Kismet/KismetSystemLibrary.h"
#include "Materials/MaterialParameterCollection.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Sound/SoundBase.h"

DEFINE_LOG_CATEGORY_STATIC(LogMarswalk, Log, All);

namespace
{
// --- suit and mission rules (planning assumptions, not measurements) ---
constexpr double TIME_SCALE = 10.0;       // mission seconds per real second: 7 m/s on screen is the planner's 0.7 m/s suit pace
constexpr double GRAVITY_SCALE = 12.0;    // time-lapse falls fast too; at Mars gravity and this speed the walker sails off every crest
constexpr double PACE_M_S = 0.7;          // tools/plan_route.py
constexpr double PUSH = 1.5;              // Shift (run): half again as fast, at 1.8x the oxygen
constexpr double START_HOUR = 13.75;      // airlock opens 13:45 LMST: the 3.1 h plan ends about half an hour before sunset
constexpr double O2_HOURS = 4.0;          // oxygen for the plan plus about 30% reserve at a steady walk
constexpr double DOSE_LIMIT_UGY = 250.0;  // dose rule for one EVA
constexpr double SAMPLE_HOLD_S = 3.0;     // hold E this long (real seconds); the mission clock runs the full 30 minutes
constexpr double SAMPLE_RADIUS_M = 7.0;
constexpr double CARD_RADIUS_M = 25.0;
constexpr double HOME_RADIUS_M = 14.0;
constexpr int32 STORM_AFTER_SAMPLES = 2;
constexpr double STORM_WAIT_H = 1.0;      // sheltering in the habitat until the dose rate falls back (assumption; no dose counted inside)
constexpr double REFILL_MIN = 10.0;       // topping up the suit oxygen at the airlock
constexpr double SLOPE_LIMIT = 20.0;
constexpr double OFF_ROUTE_M = 15.0;
const TCHAR* G = TEXT("/Game/Marswalk");
const TCHAR* COMPASS[] = {TEXT("N"), TEXT("NE"), TEXT("E"), TEXT("SE"), TEXT("S"), TEXT("SW"), TEXT("W"), TEXT("NW")};
const TCHAR* DEG = TEXT("°");
const TCHAR* UGY = TEXT("µGy");

using FRow = TMap<FString, FString>;

// Python's % (result takes the sign of the divisor).
double PyMod(double A, double B) { const double R = FMath::Fmod(A, B); return R < 0 ? R + B : R; }

TArray<FRow> ReadCsv(const FString& Path)
{
	TArray<FRow> Rows;
	FString Src;
	if (!FFileHelper::LoadFileToString(Src, *Path)) return Rows;
	// RFC 4180: quoted fields may hold commas and "" escapes (stops.csv notes do).
	FString Cell;
	bool bQuoted = false;
	TArray<FString> Cur;
	auto EndCell = [&] { Cur.Add(Cell); Cell.Reset(); };
	TArray<TArray<FString>> All;
	for (int32 i = 0; i < Src.Len(); ++i)
	{
		const TCHAR C = Src[i];
		if (bQuoted)
		{
			if (C == '"' && i + 1 < Src.Len() && Src[i + 1] == '"') { Cell += '"'; ++i; }
			else if (C == '"') bQuoted = false;
			else Cell += C;
		}
		else if (C == '"') bQuoted = true;
		else if (C == ',') EndCell();
		else if (C == '\n') { EndCell(); All.Add(MoveTemp(Cur)); Cur.Reset(); }
		else if (C != '\r') Cell += C;
	}
	if (!Cell.IsEmpty() || Cur.Num()) { EndCell(); All.Add(MoveTemp(Cur)); }
	for (int32 r = 1; r < All.Num(); ++r)
	{
		if (All[r].Num() < All[0].Num()) continue;
		FRow& Row = Rows.AddDefaulted_GetRef();
		for (int32 c = 0; c < All[0].Num(); ++c) Row.Add(All[0][c], All[r][c]);
	}
	return Rows;
}

TSharedPtr<FJsonObject> ReadJson(const FString& Path)
{
	FString Src;
	TSharedPtr<FJsonObject> Obj;
	if (FFileHelper::LoadFileToString(Src, *Path)) FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Src), Obj);
	return Obj;
}

// The site: route, stops and conditions from data/site (staged as Content/SiteData in a packaged build).
struct FSite
{
	bool bOk = false;
	TArray<FVector4> Route;          // X, Y, Z (cm), stop index or -1
	TArray<FRow> Stops, Photos;
	TSharedPtr<FJsonObject> Stats, Cond;
	TArray<int32> StopIdx;
	TArray<double> Cum;
	FString Layers[4];
	double Sunset = 0, Dec = 0, Lat = 0, SampleS = 0, QuietUgyS = 0, StormUgyS = 0;
	int32 NStops = 0;

	double S(const TCHAR* K) const { return Stats->GetNumberField(K); }
	double DoseRate(const TCHAR* K) const { return Stats->GetObjectField(TEXT("dose_rates"))->GetNumberField(K); }
	// A conditions value printed the way Python prints it: strings as-is, whole numbers without ".0".
	FString C(const TCHAR* K) const
	{
		const TSharedPtr<FJsonValue> V = Cond->TryGetField(K);
		if (!V.IsValid()) return FString();
		return V->Type == EJson::String ? V->AsString() : FString::Printf(TEXT("%g"), V->AsNumber());
	}

	static const FSite& Get()
	{
		static FSite Site = Load();
		return Site;
	}

	static FSite Load()
	{
		FSite Out;
		FString Dir = FPaths::ConvertRelativePathToFull(FPaths::ProjectContentDir() / TEXT("SiteData"));
		if (!FPaths::FileExists(Dir / TEXT("route.csv")))
			Dir = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir() / TEXT("../data/site"));
		for (const FRow& R : ReadCsv(Dir / TEXT("route.csv")))
			Out.Route.Add(FVector4(FCString::Atod(*R[TEXT("X")]), FCString::Atod(*R[TEXT("Y")]), FCString::Atod(*R[TEXT("Z")]), FCString::Atoi(*R[TEXT("Stop")])));
		Out.Stops = ReadCsv(Dir / TEXT("stops.csv"));
		Out.Photos = ReadCsv(Dir / TEXT("photos/photos.csv"));
		Out.Stats = ReadJson(Dir / TEXT("route_stats.json"));
		Out.Cond = ReadJson(Dir / TEXT("conditions.json"));
		const TSharedPtr<FJsonObject> SiteJson = ReadJson(Dir / TEXT("site.json"));
		if (Out.Route.Num() < 2 || Out.Stops.Num() < 2 || Out.Photos.Num() < Out.Stops.Num() || !Out.Stats || !Out.Cond || !SiteJson)
		{
			UE_LOG(LogMarswalk, Error, TEXT("Site data missing or incomplete in %s (tools/package.sh stages it as Content/SiteData)"), *Dir);
			return Out;
		}
		TMap<int32, int32> First;
		for (int32 i = 0; i < Out.Route.Num(); ++i)
		{
			const int32 Stop = int32(Out.Route[i].W);
			if (Stop >= 0 && !First.Contains(Stop)) First.Add(Stop, i);
		}
		for (int32 k = 0; k < Out.Stops.Num(); ++k)
		{
			if (!First.Contains(k)) { UE_LOG(LogMarswalk, Error, TEXT("route.csv never reaches stop %d"), k); return Out; }
			Out.StopIdx.Add(First[k]);
		}
		Out.Cum.Add(0.0);
		for (int32 i = 1; i < Out.Route.Num(); ++i)
			Out.Cum.Add(Out.Cum.Last() + FVector::Dist(FVector(Out.Route[i]), FVector(Out.Route[i - 1])));
		const TArray<TSharedPtr<FJsonValue>>& Ti = SiteJson->GetArrayField(TEXT("thermal_inertia_range"));
		Out.Layers[0] = TEXT("HiRISE 25 cm image");
		Out.Layers[1] = FString::Printf(TEXT("Slope (green flat, red >20%s)"), DEG);
		Out.Layers[2] = FString::Printf(TEXT("THEMIS thermal inertia %.0f-%.0f SI (yellow loose, purple firm)"), Ti[0]->AsNumber(), Ti[1]->AsNumber());
		Out.Layers[3] = FString::Printf(TEXT("Hazards: no-go in red (slope >20%s or rock >0.5 m)"), DEG);
		auto HM = [](const FString& T) { return FCString::Atoi(*T.Left(2)) + FCString::Atoi(*T.Mid(3, 2)) / 60.0; };
		Out.Sunset = HM(Out.C(TEXT("sunset_lmst")));
		Out.Dec = FMath::Asin(FMath::Sin(FMath::DegreesToRadians(25.19)) * FMath::Sin(FMath::DegreesToRadians(Out.Cond->GetNumberField(TEXT("ls_deg")))));
		Out.Lat = FMath::DegreesToRadians(-4.808);
		Out.SampleS = Out.Stats->GetObjectField(TEXT("assumptions"))->GetNumberField(TEXT("stop_minutes")) * 60.0;
		Out.QuietUgyS = Out.DoseRate(TEXT("quiet_mGy_day")) * 1000 / 86400;
		Out.StormUgyS = Out.DoseRate(TEXT("storm_mGy_day")) * 1000 / 86400;
		Out.NStops = Out.Stops.Num() - 1;
		Out.bOk = true;
		return Out;
	}

	const FString& Title(int32 K) const { return Stops[K][TEXT("Title")]; }
	FVector2D StopXY(int32 K) const { return FVector2D(Route[StopIdx[K]].X, Route[StopIdx[K]].Y); }
};

// Sun elevation and azimuth (deg, azimuth clockwise from north) at the site.
void SunAngles(const FSite& S, double HourLmst, double& El, double& Az)
{
	const double H = FMath::DegreesToRadians((HourLmst + S.Cond->GetNumberField(TEXT("lmst_to_ltst_h")) - 12) * 15);
	const double E = FMath::Asin(FMath::Sin(S.Lat) * FMath::Sin(S.Dec) + FMath::Cos(S.Lat) * FMath::Cos(S.Dec) * FMath::Cos(H));
	const double A = FMath::Atan2(-FMath::Sin(H) * FMath::Cos(S.Dec), FMath::Cos(S.Lat) * FMath::Sin(S.Dec) - FMath::Sin(S.Lat) * FMath::Cos(S.Dec) * FMath::Cos(H));
	El = FMath::RadiansToDegrees(E);
	Az = PyMod(FMath::RadiansToDegrees(A), 360);
}

// Compass bearing of an Unreal XY offset (X east, Y south).
double Bearing(double Dx, double Dy) { return PyMod(FMath::RadiansToDegrees(FMath::Atan2(Dx, -Dy)), 360); }

int32 Nearest(const FSite& S, double X, double Y, double& OffM)
{
	double Best = 1e30;
	int32 Bi = 0;
	for (int32 i = 0; i < S.Route.Num(); ++i)
	{
		const double D = FMath::Square(S.Route[i].X - X) + FMath::Square(S.Route[i].Y - Y);
		if (D < Best) { Best = D; Bi = i; }
	}
	OffM = FMath::Sqrt(Best) / 100;
	return Bi;
}

FString Hm(double Hours)
{
	const int32 H = int32(Hours);
	return FString::Printf(TEXT("%d h %02d"), H, FMath::RoundToInt((Hours - H) * 60));
}

FString Clock(double Hour)
{
	const int32 H = int32(Hour);
	return FString::Printf(TEXT("%02d:%02d"), H % 24, int32((Hour - H) * 60));
}

// Oxygen use relative to a steady walk on the flat: resting 0.6, climbing costs extra, pushing 1.8x.
double O2Factor(double SpeedMS, double ClimbMS, bool bPushing, bool bDrilling)
{
	if (bDrilling) return 0.8;
	if (SpeedMS < 0.1) return 0.6;
	const double Grade = FMath::Max(ClimbMS, 0.0) / FMath::Max(SpeedMS, 0.1);
	return (1.0 + 6.0 * Grade) * (bPushing ? 1.8 : 1.0);
}

// 0-100: science first, then coming home inside the rules.
int32 Score(const FSite& S, int32 NSamples, int32 NPhotos, double Dose, double O2, double BackHour, bool bFailed)
{
	if (bFailed) return 0;
	double Sc = 15.0 * NSamples + 2.5 * NPhotos;
	Sc += Dose <= DOSE_LIMIT_UGY ? 15.0 : FMath::Max(0.0, 15.0 - (Dose - DOSE_LIMIT_UGY) / 10.0);
	Sc += 10.0 * FMath::Min(O2 / 0.15, 1.0);
	Sc += BackHour <= S.Sunset ? 5.0 : 0.0;
	return FMath::RoundToInt(Sc);
}

FString BriefText(const FSite& S)
{
	return FString::Printf(TEXT("Science goal: sample a boxwork ridge and the hollow beside it to learn how long groundwater flowed here.\n\n"))
		+ FString::Printf(TEXT("Route  %.1f km loop, %d stops, %.0f m of climb, planned %.1f h.\n"), S.S(TEXT("distance_m")) / 1000, S.NStops, S.S(TEXT("climb_m")), S.S(TEXT("eva_time_h")))
		+ FString::Printf(TEXT("The line avoids slopes over %.0f%s and rock over 0.5 m (HiRISE 1 m elevation).\n\n"), SLOPE_LIMIT, DEG)
		+ FString::Printf(TEXT("Suit  %.0f h of oxygen at a steady walk. Climbing and pushing the pace use more.\n"), O2_HOURS)
		+ FString::Printf(TEXT("Radiation  quiet Sun today: %.0f %s for the plan (Curiosity RAD). Limit for this EVA: %.0f %s.\n"), S.S(TEXT("dose_quiet_mGy")) * 1000, UGY, DOSE_LIMIT_UGY, UGY)
		+ FString::Printf(TEXT("Daylight  airlock opens %s LMST, sunset %s. Air %s to %s %sC, %s Pa (REMS sol %s).\n\n"), *Clock(START_HOUR), *S.C(TEXT("sunset_lmst")),
			*S.C(TEXT("air_min_c")), *S.C(TEXT("air_max_c")), DEG, *S.C(TEXT("pressure_pa")), *S.C(TEXT("sol")))
		+ FString::Printf(TEXT("The walk is shown as a %.0fx time-lapse: the suit pace is %g m/s, the clock, oxygen and dose run at mission time.\n"), TIME_SCALE, PACE_M_S)
		+ TEXT("Controls  [W A S D] walk, [Mouse] look, hold [Shift] to run (uses more oxygen).\n")
		+ TEXT("At each stake: hold [E] to drill a core, press [F] to photograph the outcrop next to Curiosity's own frame.");
}

FString PlanText(const FSite& S)
{
	TArray<FString> Legs;
	for (int32 i = 1; i < S.Stops.Num(); ++i)
		Legs.Add(FString::Printf(TEXT("  %d  %s  (%.0f m)"), i, *S.Title(i), FCString::Atod(*S.Stops[i][TEXT("DistM")])));
	return FString(TEXT("HABITAT PLAN: Boxwork ridges, Mount Sharp\nScience goal: sample ridges and hollows to date the groundwater\n\n"))
		+ FString::Printf(TEXT("Route  %.2f km loop | climb %.0f m | steepest %.0f%s\n"), S.S(TEXT("distance_m")) / 1000, S.S(TEXT("climb_m")), S.S(TEXT("steepest_slope_deg")), DEG)
		+ FString::Printf(TEXT("Walk %.0f min + %g min at stops = EVA %.1f h\n"), S.S(TEXT("walk_time_min")), S.S(TEXT("stop_time_min")), S.S(TEXT("eva_time_h")))
		+ FString::Printf(TEXT("Dose (RAD, quiet Sun): %.0f %s  |  whole EVA in a storm: %.0f %s\n"), S.S(TEXT("dose_quiet_mGy")) * 1000, UGY, S.S(TEXT("dose_storm_mGy")) * 1000, UGY)
		+ FString::Printf(TEXT("Stops:\n%s\n\n"), *FString::Join(Legs, TEXT("\n")))
		+ FString::Printf(TEXT("Conditions sol %s (REMS): air %s to %s %sC, ground %s to %s %sC, %s Pa, UV %s\nSunrise %s, sunset %s LMST\n\n"),
			*S.C(TEXT("sol")), *S.C(TEXT("air_min_c")), *S.C(TEXT("air_max_c")), DEG, *S.C(TEXT("ground_min_c")), *S.C(TEXT("ground_max_c")), DEG,
			*S.C(TEXT("pressure_pa")), *S.C(TEXT("uv_index")), *S.C(TEXT("sunrise_lmst")), *S.C(TEXT("sunset_lmst")))
		+ FString::Printf(TEXT("No-go: slope >%.0f%s or rock/ledge >0.5 m (%.0f%% of the site)"), SLOPE_LIMIT, DEG, S.S(TEXT("nogo_fraction")) * 100);
}

const TPair<const TCHAR*, const TCHAR*> BUTTONS[] = {
	{TEXT("BtnMap"), TEXT("M")}, {TEXT("BtnBack"), TEXT("M")}, {TEXT("BtnHudMap"), TEXT("M")}, {TEXT("BtnLayer"), TEXT("L")}, {TEXT("BtnHudLayer"), TEXT("L")},
	{TEXT("BtnPhoto"), TEXT("F")}, {TEXT("BtnRestart"), TEXT("R")}, {TEXT("BtnStart"), TEXT("Start")}, {TEXT("BtnEnd"), TEXT("X")}};

const FKey* KeyFor(const FString& K)
{
	static const TMap<FString, FKey> Keys = {{TEXT("M"), EKeys::M}, {TEXT("L"), EKeys::L}, {TEXT("K"), EKeys::K}, {TEXT("E"), EKeys::E},
		{TEXT("F"), EKeys::F}, {TEXT("R"), EKeys::R}, {TEXT("Enter"), EKeys::Enter}, {TEXT("LeftShift"), EKeys::LeftShift}, {TEXT("Tab"), EKeys::Tab}, {TEXT("X"), EKeys::X}};
	return Keys.Find(K);
}

const FLinearColor RED(1.0f, 0.25f, 0.2f, 1);
}

bool UMarswalkMission::DoesSupportWorldType(const EWorldType::Type WorldType) const
{
	return WorldType == EWorldType::Game || WorldType == EWorldType::PIE;
}

void UMarswalkMission::OnWorldBeginPlay(UWorld& World)
{
	Super::OnWorldBeginPlay(World);
	if (!FSite::Get().bOk) return;
	Mpc = LoadObject<UMaterialParameterCollection>(nullptr, *FString::Printf(TEXT("%s/MPC_Marswalk.MPC_Marswalk"), G));
	for (const TCHAR* N : {TEXT("breath"), TEXT("hum"), TEXT("step"), TEXT("drill"), TEXT("beep"), TEXT("alarm"), TEXT("tick")})
		Snd.Add(N, LoadObject<USoundBase>(nullptr, *FString::Printf(TEXT("%s/Audio/S_%s.S_%s"), G, N, N)));
	Sun = UGameplayStatics::GetActorOfClass(&World, ADirectionalLight::StaticClass());
	if (UClass* M = LoadClass<AActor>(nullptr, *FString::Printf(TEXT("%s/BP_Marswalk.BP_Marswalk_C"), G)))
		Manager = UGameplayStatics::GetActorOfClass(&World, M);
	TArray<AActor*> Found;
	UGameplayStatics::GetAllActorsWithTag(&World, TEXT("PlanOnly"), Found);
	PlanOnly = Found;
	UGameplayStatics::GetAllActorsWithTag(&World, TEXT("BeaconLabel"), Found);
	Labels = Found;
	if (Mpc) UKismetMaterialLibrary::SetScalarParameterValue(&World, Mpc, TEXT("Layer"), 0.f);
	for (AActor* A : PlanOnly) A->SetActorHiddenInGame(true);
	FString Jobs = FPlatformMisc::GetEnvironmentVariable(TEXT("MARSWALK_JOBS"));
	JobDir = Jobs.IsEmpty() ? FPaths::ConvertRelativePathToFull(FPaths::ProjectDir() / TEXT("../.scratch/ue_jobs")) : Jobs;
	bReady = true;
	UE_LOG(LogMarswalk, Display, TEXT("Mission ready: %d stops, key jobs in %s"), FSite::Get().NStops, *JobDir);
}

// --- widget helpers ---
UWidget* UMarswalkMission::W(const TCHAR* Name) const
{
	UWidget* X = Widget ? Widget->GetWidgetFromName(Name) : nullptr;
	if (!X) UE_LOG(LogMarswalk, Warning, TEXT("WBP_HUD has no widget %s"), Name);
	return X;
}

void UMarswalkMission::Text(const TCHAR* Name, const FString& S) const
{
	if (UTextBlock* Tb = Cast<UTextBlock>(W(Name))) Tb->SetText(FText::FromString(S));
}

void UMarswalkMission::Show(const TCHAR* Name, bool bOn) const   // children (buttons) stay clickable
{
	if (UWidget* X = W(Name)) X->SetVisibility(bOn ? ESlateVisibility::SelfHitTestInvisible : ESlateVisibility::Collapsed);
}

void UMarswalkMission::Bar(const TCHAR* Name, double Frac, const FLinearColor* Color) const
{
	if (UProgressBar* B = Cast<UProgressBar>(W(Name)))
	{
		B->SetPercent(FMath::Clamp(Frac, 0.0, 1.0));
		if (Color) B->SetFillColorAndOpacity(*Color);
	}
}

void UMarswalkMission::Play(FName Name, float Volume, float Pitch)
{
	if (USoundBase* S = Snd.FindRef(Name)) UGameplayStatics::PlaySound2D(GetWorld(), S, Volume, Pitch);
}

void UMarswalkMission::Loop(FName Name, bool bOn, float Volume, float Pitch)
{
	UAudioComponent* C = Loops.FindRef(Name);
	USoundBase* S = Snd.FindRef(Name);
	if (bOn && !C && S) C = Loops.Add(Name, UGameplayStatics::SpawnSound2D(GetWorld(), S, Volume, Pitch));
	if (!C) return;
	if (bOn)
	{
		C->SetVolumeMultiplier(Volume);
		C->SetPitchMultiplier(Pitch);
	}
	else
	{
		C->Stop();
		Loops.Add(Name, nullptr);
	}
}

void UMarswalkMission::Say(const FString& S, double Seconds)
{
	Note = S;
	NoteUntil = T + Seconds * TIME_SCALE;
}

// --- commands ---
void UMarswalkMission::Press(const FString& K)
{
	const FSite& S = FSite::Get();
	UWorld* World = GetWorld();
	APlayerController* Pc = UGameplayStatics::GetPlayerController(World, 0);
	if (!bReady || !Pc) return;
	if (K == TEXT("L"))
	{
		Layer = (Layer + 1) % 4;
		if (Mpc) UKismetMaterialLibrary::SetScalarParameterValue(World, Mpc, TEXT("Layer"), float(Layer));
		Say(TEXT("Layer: ") + S.Layers[Layer], 4);
	}
	else if (K == TEXT("K")) SetStorm(!bStorm);
	else if (K == TEXT("M"))
	{
		bPlan = !bPlan;
		AActor* Target = bPlan ? Manager.Get() : Cast<AActor>(UGameplayStatics::GetPlayerPawn(World, 0));
		Pc->SetViewTargetWithBlend(Target, 1.5f, VTBlend_EaseInOut, 2.0f, false);
		for (AActor* A : PlanOnly) A->SetActorHiddenInGame(!bPlan);
	}
	else if (K == TEXT("Enter") && State == TEXT("brief"))
	{
		State = TEXT("eva");
		Play(TEXT("beep"));
		Say(TEXT("Airlock open. Follow the line to stop 1."), 6);
	}
	else if (K == TEXT("Enter") && State == TEXT("base"))   // refill, sit out the storm if there is one, go back out
	{
		const double Wait = REFILL_MIN * 60 + (bStorm ? STORM_WAIT_H * 3600 : 0);
		T += Wait;
		O2 = 1.0;
		bLeftHome = false;
		State = TEXT("eva");
		SetStorm(false);
		Play(TEXT("beep"));
		Say(FString::Printf(TEXT("Oxygen full. %.0f min in the habitat. Back out for the remaining cores."), Wait / 60), 6);
	}
	else if (K == TEXT("X") && State == TEXT("base")) Finish();
	else if (K == TEXT("Start")) Press(State == TEXT("debrief") ? TEXT("R") : TEXT("Enter"));
	else if (K == TEXT("Tab")) bFree = !bFree;
	else if (K == TEXT("F")) Once.Add(TEXT("F"));
	else if (K == TEXT("R")) Pc->RestartLevel();
}

void UMarswalkMission::SetStorm(bool bOn)
{
	bStorm = bOn;
	Loop(TEXT("alarm"), bOn, 0.5f);
}

void UMarswalkMission::Finish(const FString& InFailed)
{
	State = TEXT("debrief");
	Failed = InFailed;
	TArray<FName> Names;
	Loops.GetKeys(Names);
	for (FName N : Names) Loop(N, false);
	Play(TEXT("beep"));
}

// tools/queue_server.py writes a key (such as R) to <MARSWALK_JOBS>/key; we delete it and press the key.
// A fixed name, not a folder listing: a packaged app may stat a file on another volume but not list the folder.
void UMarswalkMission::PollJobs(float Dt)
{
	JobAcc += Dt;
	if (JobAcc < 0.3f || JobDir.IsEmpty()) return;
	JobAcc = 0.f;
	IPlatformFile& Disk = IPlatformFile::GetPlatformPhysical();
	const FString File = JobDir / TEXT("key");
	if (!Disk.FileExists(*File)) return;
	FString Key;
	FFileHelper::LoadFileToString(Key, &Disk, *File);
	const bool bDeleted = Disk.DeleteFile(*File);   // before pressing: R tears this world down
	UE_LOG(LogMarswalk, Display, TEXT("Key from %s: %s%s"), *File, *Key.TrimStartAndEnd(), bDeleted ? TEXT("") : TEXT(" (could not delete it)"));
	if (!bDeleted) { JobDir.Empty(); return; }   // never press the same key every poll
	Press(Key.TrimStartAndEnd());
}

void UMarswalkMission::Tick(float Dt)
{
	Super::Tick(Dt);
	if (bReady) Step(Dt);
}

// --- per frame ---
void UMarswalkMission::Step(float Dt)
{
	const FSite& S = FSite::Get();
	UWorld* World = GetWorld();
	APlayerController* Pc = UGameplayStatics::GetPlayerController(World, 0);
	APawn* Pawn = UGameplayStatics::GetPlayerPawn(World, 0);
	if (!Pc || !Pawn) return;
	PollJobs(Dt);
	if (!Widget)
	{
		UClass* HudClass = LoadClass<UUserWidget>(nullptr, *FString::Printf(TEXT("%s/WBP_HUD.WBP_HUD_C"), G));
		TArray<UUserWidget*> Found;
		if (HudClass) UWidgetBlueprintLibrary::GetAllWidgetsOfClass(World, Found, HudClass, false);
		for (UUserWidget* X : Found)
			if (X->IsInViewport()) { Widget = X; break; }
		if (!Widget) return;   // BP_Marswalk creates it on BeginPlay
		Text(TEXT("TxtStats"), PlanText(S));
		Widget->SetCursor(EMouseCursor::None);          // ImgCursor is the pointer
		if (UWidget* C = W(TEXT("ImgCursor"))) C->SetRenderTransformAngle(-30.f);
		Text(TEXT("TxtKeys"), TEXT("[W A S D] walk     [Mouse] look     [Shift] run     hold [E] drill     [Tab] mouse cursor on/off"));
		if (AActor* Ps = UGameplayStatics::GetActorOfClass(World, APlayerStart::StaticClass()))
			if ((Pawn->GetActorLocation() - Ps->GetActorLocation()).Size() > 500)   // PIE can spawn at the editor camera
			{
				Pawn->SetActorLocation(Ps->GetActorLocation(), false, nullptr, ETeleportType::TeleportPhysics);
				Pc->SetControlRotation(Ps->GetActorRotation());
			}
	}
	for (const TCHAR* K : {TEXT("M"), TEXT("L"), TEXT("K"), TEXT("Enter"), TEXT("R"), TEXT("Tab"), TEXT("X")})
		if (Pc->WasInputKeyJustPressed(*KeyFor(K))) Press(K);
	if (!IsValid(Widget) || !Widget->IsInViewport()) return;   // R: the level is going away
	TSet<FString> Down;
	for (const auto& B : BUTTONS)
		if (UButton* Btn = Cast<UButton>(W(B.Key)); Btn && Btn->IsPressed()) Down.Add(B.Key);
	for (const auto& B : BUTTONS)
		if (Down.Contains(B.Key) && !Held.Contains(B.Key)) Press(B.Value);
	Held = Down;
	if (!IsValid(Widget) || !Widget->IsInViewport()) return;
	const bool bCursor = State != TEXT("eva") || bPlan || bFree;
	if (int32(bCursor) != Cursor)
	{
		Cursor = bCursor;
		Pc->SetShowMouseCursor(bCursor);
		if (bCursor)
		{
			UWidgetBlueprintLibrary::SetInputMode_UIOnlyEx(Pc, nullptr, EMouseLockMode::DoNotLock, false);   // lets go of the mouse
			UWidgetBlueprintLibrary::SetInputMode_GameAndUIEx(Pc, nullptr, EMouseLockMode::DoNotLock, false, false);
		}
		else UWidgetBlueprintLibrary::SetInputMode_GameOnly(Pc, false);
	}

	UCharacterMovementComponent* Move = Pawn->FindComponentByClass<UCharacterMovementComponent>();
	if (Move && Move->GravityScale != GRAVITY_SCALE) Move->GravityScale = GRAVITY_SCALE;
	const bool bEva = State == TEXT("eva");
	const bool bPushing = bEva && Pc->IsInputKeyDown(EKeys::LeftShift);
	const FVector Loc = Pawn->GetActorLocation();
	FHitResult Hit;
	const bool bHit = UKismetSystemLibrary::LineTraceSingle(World, Loc, Loc - FVector(0, 0, 600), UEngineTypes::ConvertToTraceType(ECC_Visibility),
		true, {Pawn}, EDrawDebugTrace::None, Hit, true);
	const FVector N = bHit ? Hit.ImpactNormal : FVector::UpVector;
	const double Slope = FMath::RadiansToDegrees(FMath::Acos(FMath::Clamp(N.Z, -1.0, 1.0)));
	if (bEva)
	{
		// The body stands square to the ground: the view pitches with the slope ahead and rolls with the cross slope.
		const FRotator Rot = Pc->GetControlRotation();
		const double Y = FMath::DegreesToRadians(Rot.Yaw);
		const double Nz = FMath::Max(N.Z, 0.3);
		const double WantP = 0.7 * FMath::RadiansToDegrees(FMath::Atan(-(N.X * FMath::Cos(Y) + N.Y * FMath::Sin(Y)) / Nz));
		const double WantR = 0.8 * FMath::RadiansToDegrees(FMath::Atan((-N.X * FMath::Sin(Y) + N.Y * FMath::Cos(Y)) / Nz));
		const double K = FMath::Min(1.0, Dt * 4.0);
		// head sway rides on the view angles; moving the template camera component itself throws it 30 m up
		const double NewP = LeanP + (WantP - Sway * FMath::Abs(FMath::Sin(Phase)) - LeanP) * K;
		const double NewR = LeanR + (WantR + 0.6 * Sway * FMath::Sin(Phase) - LeanR) * K;
		const double Pitch = PyMod(Rot.Pitch + 180, 360) - 180 + NewP - LeanP;
		Pc->SetControlRotation(FRotator(FMath::Clamp(Pitch, -85.0, 85.0), Rot.Yaw, NewR));
		LeanP = NewP;
		LeanR = NewR;
		if (Slope > SLOPE_LIMIT)   // too steep to stand on: boots slide downhill
			Pawn->AddMovementInput(FVector(N.X, N.Y, 0).GetSafeNormal(), FMath::Min((Slope - SLOPE_LIMIT) / 10.0, 1.0), true);
	}
	double OffM;
	const int32 I = Nearest(S, Loc.X, Loc.Y, OffM);
	const double HomeM = FMath::Sqrt(FMath::Square(S.Route[0].X - Loc.X) + FMath::Square(S.Route[0].Y - Loc.Y)) / 100;
	int32 Near = 1;
	for (int32 k = 2; k < S.Stops.Num(); ++k)
		if (FVector2D::Distance(S.StopXY(k), FVector2D(Loc)) < FVector2D::Distance(S.StopXY(Near), FVector2D(Loc))) Near = k;
	const double NearM = FVector2D::Distance(S.StopXY(Near), FVector2D(Loc)) / 100;
	const bool bCanDrill = bEva && NearM < SAMPLE_RADIUS_M && !Samples.Contains(Near);
	const bool bDrilling = bCanDrill && Pc->IsInputKeyDown(EKeys::E);
	if (Move)
	{
		const double Hill = FMath::Min(FMath::Max(1.0 - 3.5 * Grade, 0.3), 1.35);   // the suit slows on a climb, lengthens its stride downhill
		Move->MaxWalkSpeed = (!bEva || bDrilling) ? 0.f : float(PACE_M_S * 100 * TIME_SCALE * (bPushing ? PUSH : 1.0) * Hill);
	}

	// motion since last frame (on-screen metres; mission pace is this / TIME_SCALE)
	if (!bHaveLast) { Last = Loc; bHaveLast = true; }
	const double StepM = FMath::Sqrt(FMath::Square(Loc.X - Last.X) + FMath::Square(Loc.Y - Last.Y)) / 100;
	const double Climb = (Loc.Z - Last.Z) / 100;
	Last = Loc;
	const double Speed = StepM / FMath::Max(double(Dt), 1e-4) / TIME_SCALE;
	if (StepM > 0.02) Grade += (FMath::Clamp(Climb / StepM, -0.5, 0.5) - Grade) * FMath::Min(1.0, Dt * 3.0);
	Phase += StepM / (0.55 * TIME_SCALE) * PI;   // stride phase, drives the head sway below
	Sway = (3.0 + 30.0 * FMath::Max(Grade, 0.0)) / 10.0 * FMath::Min(Speed / PACE_M_S, 1.0);   // degrees: heavier steps on a climb
	double Hour = START_HOUR + T / 3600.0;

	if (bEva)
	{
		double Mdt = Dt * TIME_SCALE;
		if (bDrilling)
		{
			Drill += Dt / SAMPLE_HOLD_S;
			Mdt = Dt / SAMPLE_HOLD_S * S.SampleS;   // the core takes 30 mission minutes
			if (Drill >= 1.0)
			{
				Drill = 0.0;
				Samples.Add(Near);
				Play(TEXT("beep"));
				Say(FString::Printf(TEXT("Core %d of %d sealed: %s."), Samples.Num(), S.NStops, *S.Title(Near)), 5);
				if (Samples.Num() == STORM_AFTER_SAMPLES && !bStorm) SetStorm(true);
			}
		}
		else Drill = FMath::Max(0.0, Drill - Dt);
		const double Factor = O2Factor(Speed, Climb / FMath::Max(double(Dt), 1e-4) / TIME_SCALE, bPushing, bDrilling);
		Effort += (Factor - Effort) * FMath::Min(1.0, Dt * 0.8);
		T += Mdt;
		O2 -= Mdt / (O2_HOURS * 3600.0) * Factor;
		Dose += Mdt * (bStorm ? S.StormUgyS : S.QuietUgyS);
		Walked += StepM;
		Stride += StepM;
		if (Stride > 0.55 * TIME_SCALE)   // one boot fall every ~0.8 s on screen
		{
			Stride = 0.0;
			Play(TEXT("step"), 0.5f, FMath::FRandRange(0.85f, 1.15f));
		}
		if (FMath::FRand() < Dt * (bStorm ? 14.0 : 0.5))
			Play(TEXT("tick"), 0.35f, FMath::FRandRange(0.9f, 1.1f));   // dose-rate ticks: sparse on a quiet day, a hail in a storm
		if ((Pc->WasInputKeyJustPressed(EKeys::F) || Once.Contains(TEXT("F"))) && NearM < CARD_RADIUS_M && !Photos.Contains(Near))
		{
			Photos.Add(Near);
			Play(TEXT("beep"), 0.7f, 1.4f);
			Say(FString::Printf(TEXT("Outcrop photographed. Compare with Curiosity's frame, sol %s."), *S.Photos[Near][TEXT("Sol")]), 5);
		}
		const double Lo = 3000.0, Hi = 201600.0 - 3000.0;   // the 1 m elevation model ends at the site box
		if (!(Lo < Loc.X && Loc.X < Hi && Lo < Loc.Y && Loc.Y < Hi))
		{
			Pawn->SetActorLocation(FVector(FMath::Clamp(Loc.X, Lo, Hi), FMath::Clamp(Loc.Y, Lo, Hi), Loc.Z), false, nullptr, ETeleportType::TeleportPhysics);
			Say(TEXT("Edge of the surveyed map: no 1 m elevation data beyond here."), 4);
		}
		if (HomeM > 40) bLeftHome = true;
		if (O2 <= 0)
		{
			O2 = 0.0;
			Finish(TEXT("OUT OF OXYGEN"));
		}
		else if (bLeftHome && HomeM < HOME_RADIUS_M)
		{
			if (Samples.Num() < S.NStops)
			{
				State = TEXT("base");   // at the airlock: refill and go again, or call it a day
				Loop(TEXT("alarm"), false);
				Play(TEXT("beep"));
			}
			else Finish();
		}
	}
	const bool bEvaNow = State == TEXT("eva");
	Loop(TEXT("hum"), State != TEXT("debrief"), 0.25f);
	Loop(TEXT("breath"), bEvaNow, 0.25f + 0.2f * float(FMath::Min(Effort, 2.5)), 0.85f + 0.2f * float(FMath::Min(Effort, 2.5)));
	Loop(TEXT("drill"), bDrilling, 0.6f);

	// Sun follows the mission clock
	double El, Az;
	SunAngles(S, Hour, El, Az);
	const double A = FMath::DegreesToRadians(Az);
	if (Sun) Sun->SetActorRotation(FRotator(-El, FMath::RadiansToDegrees(FMath::Atan2(FMath::Cos(A), -FMath::Sin(A))), 0));
	for (AActor* Lab : Labels)   // stop numbers face the walker (text renders are one-sided)
	{
		const FVector L = Lab->GetActorLocation();
		Lab->SetActorRotation(FRotator(0, FMath::RadiansToDegrees(FMath::Atan2(Loc.Y - L.Y, Loc.X - L.X)), 0));
	}

	// --- navigation ---
	TArray<int32> Todo;
	for (int32 k = 1; k < S.Stops.Num(); ++k)
		if (!Samples.Contains(k)) Todo.Add(k);
	const bool bGoHome = bStorm || Todo.IsEmpty();
	const int32 Nxt = bGoHome ? 0 : Todo[0];
	const FVector2D Tgt = Nxt == 0 ? FVector2D(S.Route[0].X, S.Route[0].Y) : S.StopXY(Nxt);
	const double Dx = Tgt.X - Loc.X, Dy = Tgt.Y - Loc.Y;
	const double Heading = PyMod(Pc->GetControlRotation().Yaw + 90, 360);
	const double Brg = Bearing(Dx, Dy);
	const double BackMin = FMath::Min(S.Cum[I], S.Cum.Last() - S.Cum[I]) / 100 / PACE_M_S / 60;
	if (UWidget* Arrow = W(TEXT("ImgArrow"))) Arrow->SetRenderTransformAngle(float(PyMod(Brg - Heading + 180, 360) - 180));
	Text(TEXT("TxtDist"), FString::Printf(TEXT("%.0f m"), FMath::Sqrt(Dx * Dx + Dy * Dy) / 100));
	const FString Name = Nxt == 0 ? FString(TEXT("HABITAT")) : FString::Printf(TEXT("STOP %d  %s"), Nxt, *S.Title(Nxt).ToUpper());
	const double Deg = FMath::RadiansToDegrees(FMath::Atan(Grade));
	const FString HillTxt = Deg > 3 ? FString::Printf(TEXT("UPHILL %.0f%s: slower, more oxygen"), Deg, DEG)
		: Deg < -3 ? FString::Printf(TEXT("DOWNHILL %.0f%s"), -Deg, DEG) : FString(TEXT("level ground"));
	Text(TEXT("TxtNav"), FString::Printf(TEXT("%s   |   heading %03.0f%s %s   |   %s"), *Name, Heading, DEG, COMPASS[int32(FMath::Floor((Heading + 22.5) / 45)) % 8], *HillTxt));

	// --- checklist and clocks ---
	TArray<FString> Lines;
	for (int32 k = 1; k < S.Stops.Num(); ++k)
		Lines.Add(FString::Printf(TEXT("%s  %d  %s%s"), Samples.Contains(k) ? TEXT("[x]") : TEXT("[  ]"), k, *S.Title(k), Photos.Contains(k) ? TEXT("  +photo") : TEXT("")));
	Lines.Add(FString(bGoHome ? TEXT("[>]") : TEXT("[  ]")) + TEXT("  Return to the habitat"));
	Text(TEXT("TxtObj"), FString::Join(Lines, TEXT("\n")));
	const int32 Ev = int32(T);
	Text(TEXT("TxtClock"), FString::Printf(TEXT("EVA %d:%02d   |   %s LMST   |   walk home %.0f min"), Ev / 3600, Ev % 3600 / 60, *Clock(Hour), BackMin));

	// --- suit ---
	const double O2H = O2 * O2_HOURS / FMath::Max(Effort, 0.6);
	Text(TEXT("TxtO2"), FString::Printf(TEXT("OXYGEN  %.0f%%   about %s at this effort"), O2 * 100, *Hm(O2H)));
	const FLinearColor O2Col = O2 < 0.15 ? RED : FLinearColor(0.35f, 0.85f, 1.0f, 1);
	Bar(TEXT("BarO2"), O2, &O2Col);
	const double RateH = (bStorm ? S.StormUgyS : S.QuietUgyS) * 3600;
	Text(TEXT("TxtDose"), FString::Printf(TEXT("DOSE  %.0f of %.0f %s   %.0f %s/h"), Dose, DOSE_LIMIT_UGY, UGY, RateH, UGY));
	const double Fr = Dose / DOSE_LIMIT_UGY;
	const FLinearColor DoseCol = (Fr > 1 || bStorm) ? RED : FLinearColor(0.55f, 1.0f, 0.55f, 1);
	Bar(TEXT("BarDose"), Fr, &DoseCol);
	const double Left = S.Sunset - Hour;
	Text(TEXT("TxtDay"), FString::Printf(TEXT("DAYLIGHT  %s to sunset"), *Hm(FMath::Max(Left, 0.0))));
	const FLinearColor DayCol = Left < 0.5 ? RED : FLinearColor(1.0f, 0.8f, 0.35f, 1);
	Bar(TEXT("BarDay"), Left / (S.Sunset - START_HOUR), &DayCol);
	Text(TEXT("TxtStatus"), FString::Printf(TEXT("Slope %.0f%s   pace %.1f m/s%s   effort x%.1f\nOutside %s to %s %sC, %s Pa   %.2f km walked"),
		Slope, DEG, Speed, bPushing ? TEXT("  PUSHING") : TEXT(""), Effort, *S.C(TEXT("air_min_c")), *S.C(TEXT("air_max_c")), DEG, *S.C(TEXT("pressure_pa")), Walked / 1000));

	// --- prompt and warnings: storm > oxygen > off route > slope > daylight ---
	const bool bWantPhoto = bEvaNow && NearM < CARD_RADIUS_M && !Photos.Contains(Near);
	FString Prompt;
	if (bDrilling)   // always say what to do next, with the key
		Prompt = FString::Printf(TEXT("Keep holding [E]: drilling core, %.0f of %.0f min"), Drill * S.SampleS / 60, S.SampleS / 60);
	else if (bCanDrill)
		Prompt = FString::Printf(TEXT("HOLD [E] to drill a core at stop %d"), Near) + (bWantPhoto ? TEXT("      press [F] to photograph the outcrop") : TEXT(""));
	else if (bWantPhoto)
		Prompt = FString(TEXT("Press [F] to photograph the outcrop")) + (Samples.Contains(Near) ? FString() : FString::Printf(TEXT("      stake is %.0f m ahead: walk to it to drill"), NearM));
	else if (bEvaNow && T < NoteUntil)
		Prompt = Note;
	else if (Nxt == 0)
		Prompt = FString(Todo.Num() ? TEXT("Storm: follow the arrow home now, or walk to another stake and hold [E]") : TEXT("All cores sealed: follow the arrow")) + TEXT("      hold [Shift] to run");
	else
		Prompt = FString::Printf(TEXT("Follow the arrow and the ground line to stop %d      [W] walk   [Mouse] look   hold [Shift] to run"), Nxt);
	Text(TEXT("TxtPrompt"), Prompt);
	Show(TEXT("BarAction"), bDrilling || (bCanDrill && Drill > 0));
	Bar(TEXT("BarAction"), Drill);
	FString Warn;
	if (!bEvaNow) {}
	else if (bStorm)
	{
		const double Mult = S.DoseRate(TEXT("storm_mGy_day")) / S.DoseRate(TEXT("quiet_mGy_day"));
		Warn = FString::Printf(TEXT("SOLAR STORM  dose rate x%.0f  (Curiosity RAD, 20 May 2024)\n"), Mult)
			+ FString::Printf(TEXT("Habitat %.0f min away = +%.0f %s.  Each core here = +%.0f %s.\n"), BackMin, BackMin * 60 * S.StormUgyS, UGY, S.SampleS * S.StormUgyS, UGY)
			+ FString::Printf(TEXT("At the habitat you can refill, wait %.0f h for it to pass and come back out.  Your call."), STORM_WAIT_H);
	}
	else if (O2 < 0.15) Warn = FString::Printf(TEXT("OXYGEN %.0f%%: head for the habitat"), O2 * 100);
	else if (OffM > OFF_ROUTE_M) Warn = FString::Printf(TEXT("OFF ROUTE %.0f m: unchecked ground, return to the line"), OffM);
	else if (Slope > SLOPE_LIMIT) Warn = FString::Printf(TEXT("SLOPE %.0f%s: above the %.0f%s suit limit"), Slope, DEG, SLOPE_LIMIT, DEG);
	else if (Left < 0.75) Warn = TEXT("LESS THAN 45 min OF DAYLIGHT: head back");
	Text(TEXT("TxtWarn"), Warn);

	// --- cards ---
	const bool bHud = bEvaNow && !bPlan;
	Once.Reset();
	Show(TEXT("ImgCursor"), bCursor);
	if (bCursor)
	{
		const FVector2D Mp = UWidgetLayoutLibrary::GetMousePositionOnViewport(World);
		if (UCanvasPanelSlot* Slot = UWidgetLayoutLibrary::SlotAsCanvasSlot(W(TEXT("ImgCursor")))) Slot->SetPosition(FVector2D(Mp.X - 6.5, Mp.Y - 2));
	}
	if (UWidget* End = W(TEXT("BtnEnd"))) End->SetVisibility(State == TEXT("base") ? ESlateVisibility::Visible : ESlateVisibility::Collapsed);
	for (const TCHAR* Nm : {TEXT("ObjBox"), TEXT("SuitBox"), TEXT("ImgArrow"), TEXT("TxtDist"), TEXT("TxtNav"), TEXT("TxtPrompt"), TEXT("TxtKeys"), TEXT("KeyBtns")})
		Show(Nm, bHud);
	const int32 Card = NearM < CARD_RADIUS_M ? Near : (HomeM < CARD_RADIUS_M && bLeftHome ? 0 : -1);
	Show(TEXT("StopCard"), bHud && Card >= 0 && !bStorm);   // the storm banner takes over
	for (int32 k = 0; k < 5; ++k) Show(*FString::Printf(TEXT("ImgStop%d"), k), k == Card);
	if (Card >= 0)
	{
		const FRow &St = S.Stops[Card], &Ph = S.Photos[Card];
		Text(TEXT("TxtStop"), FString::Printf(TEXT("%d  %s\n%s\nCuriosity %s, sol %s, at this spot (NASA/JPL-Caltech)"), Card, *St[TEXT("Title")], *St[TEXT("Note")], *Ph[TEXT("Camera")], *Ph[TEXT("Sol")]));
	}
	Show(TEXT("PlanCard"), bPlan);
	Show(TEXT("BigCard"), State != TEXT("eva") && !bPlan);
	if (State == TEXT("brief"))
	{
		Text(TEXT("TxtBigTitle"), TEXT("MARSWALK  EVA-1  Boxwork ridges, Mount Sharp"));
		Text(TEXT("TxtBig"), BriefText(S));
		Text(TEXT("TxtStartBtn"), TEXT("OPEN THE AIRLOCK  [Enter]"));
	}
	else if (State == TEXT("debrief"))
	{
		Text(TEXT("TxtBigTitle"), Failed.IsEmpty() ? FString(TEXT("EVA COMPLETE")) : Failed);
		Text(TEXT("TxtBig"), Debrief(Hour));
		Text(TEXT("TxtStartBtn"), TEXT("NEW MISSION  [R]"));
	}
	else if (State == TEXT("base"))
	{
		const double LeftH = S.Sunset - Hour;
		const double Wait = REFILL_MIN + (bStorm ? STORM_WAIT_H * 60 : 0);
		Text(TEXT("TxtBigTitle"), TEXT("AIRLOCK  back at the habitat"));
		Text(TEXT("TxtBig"), FString::Printf(TEXT("Cores  %d of %d sealed.   Dose  %.0f of %.0f %s.   Oxygen  %.0f%%.\n%s LMST, %s of daylight left.\n\n"),
				Samples.Num(), S.NStops, Dose, DOSE_LIMIT_UGY, UGY, O2 * 100, *Clock(Hour), *Hm(FMath::Max(LeftH, 0.0)))
			+ (bStorm ? FString::Printf(TEXT("The storm is still up. Inside you are shielded. Waiting %.0f h for it to pass, plus %.0f min to refill, leaves %s of daylight for the cores still in the ground.\n"),
							STORM_WAIT_H, REFILL_MIN, *Hm(FMath::Max(LeftH - Wait / 60, 0.0)))
					  : FString::Printf(TEXT("Refilling the suit takes %.0f min.\n"), REFILL_MIN))
			+ TEXT("Go back out, or end the mission here and take the debrief."));
		Text(TEXT("TxtStartBtn"), FString(bStorm ? TEXT("WAIT OUT THE STORM, REFILL, GO BACK OUT") : TEXT("REFILL OXYGEN, GO BACK OUT")) + TEXT("  [Enter]"));
	}
}

FString UMarswalkMission::Debrief(double Hour) const
{
	const FSite& S = FSite::Get();
	TArray<FString> Got, Missed;
	for (int32 k = 1; k < S.Stops.Num(); ++k) (Samples.Contains(k) ? Got : Missed).Add(S.Title(k));
	const FString GotS = Got.Num() ? FString::Join(Got, TEXT(", ")) : FString(TEXT("none"));
	const double Over = Dose - DOSE_LIMIT_UGY;
	FString Verdict;
	if (!Failed.IsEmpty()) Verdict = TEXT("The suit ran dry before the airlock. Pushing the pace and climbing cost more oxygen than the plan allowed.");
	else if (Over > 0 && Samples.Num() == S.NStops) Verdict = FString::Printf(TEXT("Every core, but %.0f %s over the rule: the flight surgeon grounds you for the next EVA."), Over, UGY);
	else if (Over > 0) Verdict = FString::Printf(TEXT("%.0f %s over the dose rule. Turning back sooner would have kept you inside it."), Over, UGY);
	else if (Samples.Num() == S.NStops) Verdict = TEXT("Every core, inside every limit. Textbook.");
	else if (bStorm) Verdict = TEXT("You gave up science to stay inside the dose rule. That is the call the rule exists for.");
	else Verdict = TEXT("Home safe, with cores still in the ground.");
	return FString::Printf(TEXT("Cores  %d of %d:  %s\n"), Samples.Num(), S.NStops, *GotS)
		+ (Missed.Num() ? FString::Printf(TEXT("Left in the ground:  %s\n"), *FString::Join(Missed, TEXT(", "))) : FString())
		+ FString::Printf(TEXT("Outcrop photos  %d of %d\n\n"), Photos.Num(), S.NStops)
		+ FString::Printf(TEXT("EVA time  %s  (plan %s),  back at %s LMST, sunset %s\n"), *Hm(T / 3600), *Hm(S.S(TEXT("eva_time_h"))), *Clock(Hour), *S.C(TEXT("sunset_lmst")))
		+ FString::Printf(TEXT("Dose  %.0f %s  (limit %.0f, quiet-day plan %.0f)\n"), Dose, UGY, DOSE_LIMIT_UGY, S.S(TEXT("dose_quiet_mGy")) * 1000)
		+ FString::Printf(TEXT("Oxygen left  %.0f%%\n\n%s\n\n"), O2 * 100, *Verdict)
		+ FString::Printf(TEXT("SCORE  %d / 100"), Score(S, Samples.Num(), Photos.Num(), Dose, O2, Hour, !Failed.IsEmpty()));
}

#if WITH_DEV_AUTOMATION_TESTS
// Self-check of the suit rules: UnrealEditor Marswalk.uproject -ExecCmds="Automation RunTests Marswalk.MissionRules;Quit" -unattended -nullrhi
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMarswalkMissionRules, "Marswalk.MissionRules", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMarswalkMissionRules::RunTest(const FString&)
{
	const FSite& S = FSite::Get();
	if (!TestTrue(TEXT("site data loads"), S.bOk)) return false;
	const double PlanO2 = (S.S(TEXT("walk_time_min")) * 1.3 + S.S(TEXT("stop_time_min")) * 0.8) / 60 / O2_HOURS;
	TestTrue(FString::Printf(TEXT("the plan should use most of the oxygen but leave a reserve, uses %.2f"), PlanO2), 0.5 < PlanO2 && PlanO2 < 0.9);
	const double Quiet = S.S(TEXT("eva_time_h")) * 3600 * S.QuietUgyS;
	TestTrue(TEXT("a quiet-day EVA must sit well inside the dose limit"), Quiet < DOSE_LIMIT_UGY / 4);
	TestTrue(TEXT("staying for every core in the storm must break the limit"), S.SampleS * S.StormUgyS * (S.NStops - STORM_AFTER_SAMPLES) + Quiet > DOSE_LIMIT_UGY);
	TestEqual(TEXT("perfect score"), Score(S, 4, 4, 100, 0.3, 16.5, false), 100);
	TestEqual(TEXT("failed score"), Score(S, 4, 4, 100, 0.3, 16.5, true), 0);
	TestTrue(TEXT("flat walk factor"), O2Factor(0.7, 0.0, false, false) == 1.0 && O2Factor(0.7, 0.12, true, false) > 3);
	TestEqual(TEXT("stops.csv quoted note parses"), S.Stops[0][TEXT("Note")].Left(5), FString(TEXT("Flat,")));
	return true;
}
#endif
