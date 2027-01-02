// Copyright Tempo Simulation, LLC. All Rights Reserved

#pragma once

#include "CoreMinimal.h"
#include "Engine/DeveloperSettings.h"

#include "TempoCarlaBridgeSettings.generated.h"

/**
 * TempoCarlaBridge Plugin Settings.
 */
UCLASS(Config=Plugins, DefaultConfig)
class TEMPOCARLABRIDGE_API UTempoCarlaBridgeSettings : public UDeveloperSettings
{
	GENERATED_BODY()

public:
#if WITH_EDITOR
	virtual FText GetSectionText() const override;
#endif

	// Also true with -TempoCarlaReplaceSensors on the command line.
	bool GetReplaceCarlaSensors() const;
	bool GetUseCarlaPostProcess() const { return bUseCarlaPostProcess; }
	bool GetShareCameraRenders() const { return bShareCameraRenders; }
	bool GetUseCarlaLabels() const { return bUseCarlaLabels; }
	bool GetUseCarlaIntensity() const { return bUseCarlaIntensity; }
	bool GetSimulateLidarParticipatingMedia() const { return bSimulateLidarParticipatingMedia; }
	float GetLidarBeamDivergence() const { return LidarBeamDivergence; }

protected:
	// Whether spawning CARLA's own sensor.camera.rgb, sensor.camera.depth,
	// sensor.camera.semantic_segmentation, any of those with _fisheye, or sensor.lidar.ray_cast spawns
	// Tempo's sensor, so that clients need no change at all. Tempo's sensors are always also there under names of their own
	// (sensor.camera.tempo_rgb and so on). Read as a map loads.
	UPROPERTY(EditAnywhere, Config, Category="Sensors")
	bool bReplaceCarlaSensors = false;

	// Whether cameras take the exposure, tone curve and other post-process settings the CARLA sensor
	// would have used, rather than Tempo's own.
	UPROPERTY(EditAnywhere, Config, Category="Camera")
	bool bUseCarlaPostProcess = true;

	// Whether depth and semantic segmentation cameras take their images from the render of a camera with
	// the same pose, image size and field of view, a color camera if there is one, rather than rendering
	// the same view again.
	UPROPERTY(EditAnywhere, Config, Category="Camera")
	bool bShareCameraRenders = true;

	// Whether the first semantic segmentation camera gives Tempo a label table with CARLA's classes and
	// IDs, for every Tempo sensor in the world, in place of the project's own. Without it the cameras send
	// whatever labels Tempo is set up with.
	UPROPERTY(EditAnywhere, Config, Category="Camera")
	bool bUseCarlaLabels = true;

	// Whether lidar intensity is CARLA's, which depends on distance and atmosphere_attenuation_rate
	// alone. If not, it is Tempo's, which also depends on the angle the beam meets the surface at. The
	// drop-off by intensity applies to whichever is used.
	UPROPERTY(EditAnywhere, Config, Category="Lidar")
	bool bUseCarlaIntensity = true;

	// Whether fog, dust and smoke weaken a lidar's returns and add their own. Without them, and with CARLA's
	// intensity, the lidar stops rendering after the depth pass, which costs less. Off as CARLA's lidar has fog
	// only as atmosphere_attenuation_rate, which its intensity already has. Read as a lidar spawns.
	UPROPERTY(EditAnywhere, Config, Category="Lidar")
	bool bSimulateLidarParticipatingMedia = false;

	// The width of a lidar beam in degrees, which sets the resolution the lidar renders at. CARLA's
	// lidar has no such attribute.
	UPROPERTY(EditAnywhere, Config, Category="Lidar", meta=(ClampMin=0.01, UIMin=0.01, UIMax=1.0))
	float LidarBeamDivergence = 0.35f;
};
