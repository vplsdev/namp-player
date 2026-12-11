
#include <TargetConditionals.h>
#if TARGET_OS_IOS == 1
  #import <UIKit/UIKit.h>
#else
  #import <Cocoa/Cocoa.h>
#endif

#define IPLUG_AUVIEWCONTROLLER IPlugAUViewController_vNAMParametric
#define IPLUG_AUAUDIOUNIT IPlugAUAudioUnit_vNAMParametric
#import <NAMParametricAU/IPlugAUAudioUnit.h>
#import <NAMParametricAU/IPlugAUViewController.h>

//! Project version number for NAMParametricAU.
FOUNDATION_EXPORT double NAMParametricAUVersionNumber;

//! Project version string for NAMParametricAU.
FOUNDATION_EXPORT const unsigned char NAMParametricAUVersionString[];

@class IPlugAUViewController_vNAMParametric;
