#pragma once

// CIRRUS -- DX7 pad, voice index 4 from DX7_Pads_with_Cirrus.syx,
// converted to AMY wire format via amy/fm.py (AMYPatch.from_dx7).
//
// Wire prefix "u1024" tells AMY's parser to store the rest of the
// message as user patch number 1024 (first user-patch slot,
// _PATCHES_FIRST_USER_PATCH in lib/AMY/src/patches.c).
//
// To use:
//   amy_add_message(CIRRUS_PATCH_STORE);  // store it
//   amy_event e = amy_default_event();
//   e.synth = 1; e.num_voices = 6; e.patch_number = CIRRUS_PATCH_NUMBER;
//   amy_add_event(&e);

#define CIRRUS_PATCH_NUMBER 1024

// Non-const so amy_add_message() (which takes char*) can accept it
// without a cast. AMY does not modify the message string.
static char CIRRUS_PATCH_STORE[] =
    "u1024"
    "v2a0.420448,0,0,1,0,0P0.25"
    "A0,0.000188,1,0.297302,711,1,1701,0.210224,32400,0.000188L1I1Z"
    "v3a2,0,0,1,0,0f1.348963P0.25"
    "A0,0.000188,52,0.081052,1970,1,0,1,6000,0.000188L1Z"
    "v4a0.420448,0,0,1,0,0P0.25"
    "A0,0.000188,1,0.297302,2012,1,1701,0.210224,8544,0.000188L1I1.00875Z"
    "v5a2,0,0,1,0,0f1.202264P0.25"
    "A0,0.000188,52,0.081052,1970,1,0,1,6000,0.000188L1Z"
    "v6a0.420448,0,0,1,0,0P0.25"
    "A0,0.000188,1,0.297302,2012,1,1701,0.210224,8544,0.000188L1I0.99125Z"
    "v7a2,0,0,1,0,0f1P0.25"
    "A0,0.000188,52,0.081052,1970,1,0,1,6000,0.000188L1Z"
    "v1w4a1f5.833333P0.25Z"
    "v0w8a1,0,1,0,0,0f0,1,0,1,0,0b0.00125"
    "A0,1,0,1,0,1,0,1,179,1L1O2,3,4,5,6,7o5Z";
