#pragma once

#include "Containers/Ticker.h"
#include "CoreMinimal.h"
#include "Modules/ModuleManager.h"

#include "GSCOrbitSDKFork.h"
#include "Orbit/OrbitEasyApi.h"

class UWorld;

class GSCORBITSDK_API FGSCOrbitSDK : public IModuleInterface {
 public:
  static FGSCOrbitSDK &Get();
  static bool IsAvailable();

  virtual void StartupModule() override;
  virtual void ShutdownModule() override;

  // 由外部调用
  int32 EndGame(const std::string &CustomData = std::string{});
  bool SdkEnabled() const;
  int32 GetMapId() const;
  std::string GetMapPath() const { return MapPath; }
  void SetOnEndGame(std::function<void()> onEndGame);
  int32 NotifyProcessReady(int32_t port, const std::string &CustomData = std::string{});

  bool RequireGameplayReady(const UWorld &World);
  void SetGameplayReady(UWorld &World);
  void FailGameplayStartup(const UWorld &World, const char *Reason);
  bool CanAcceptPlayers() const;

  void SetBeforeForkCallback(FGSCOrbitSDKFork::FGSCOrbitForkPhaseCallback Callback);
  void SetAfterForkCallback(FGSCOrbitSDKFork::FGSCOrbitForkPhaseCallback Callback);
  bool IsSeedProcess();

 private:
  bool Tick(float DeltaTime);
  int InitSDK();
  void DestroySdk();
  void OnMapLoadStarted(const FString &MapPackage);
  void OnMapLoadComplete(UWorld *LoadedWorld);
  bool MatchesLaunchWorld(const UWorld &World) const;
  bool HasStartupTimedOut() const;
  void TryNotifyStartupReady();
  void FailStartup(const char *Reason);

  static void Shutdown();
  ORBIT_CLIENT_SDK_NAMESPACE_ID::orbit_client_sdk::OrbitClientCallbacks BuildCallbacks();
  static void HandleOrbitLog(const ORBIT_CLIENT_SDK_NAMESPACE_ID::orbit_client_sdk::OrbitClientLogRecord &Record);

  int32 MapId = 0;
  std::string MapPath;
  FString LaunchMapPackage;
  TWeakObjectPtr<UWorld> LoadedStartupWorld;
  TWeakObjectPtr<UWorld> GameplayReadyWorld;
  time_t StartUpTimeout = 0;
  time_t EndGameTimeout = 0;
  int32_t EndGameTimeoutConfig = 0;

  FTSTicker::FDelegateHandle TickerHandle;
  FDelegateHandle PreLoadMapHandle;
  FDelegateHandle PostLoadMapHandle;
  bool bInitialized = false;
  bool bWaitForGameplayReady = false;
  bool bLoadingStartupMap = false;
  enum class EStartupState : uint8 { Pending, Ready, Failed };
  EStartupState StartupState = EStartupState::Pending;
  std::function<void()> onEndGameCallback;

  FGSCOrbitSDKFork ForkData;
};
