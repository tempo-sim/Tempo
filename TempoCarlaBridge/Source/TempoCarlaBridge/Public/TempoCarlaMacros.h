// Copyright Tempo Simulation, LLC. All Rights Reserved

#pragma once

// Include before CARLA's headers. The Asio code in them uses Windows's TRUE and FALSE, which Unreal
// removes after it includes <windows.h>, and which CARLA itself leaves defined.
#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif
