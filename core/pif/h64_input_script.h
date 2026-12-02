// Harissa64 V2 - scripted controller input, shared by h64test (--input) and
// the Xbox front end (input= in harissa64v2.ini), so that the same scene
// can be played on the host and in Xenia.
//
// Syntax: comma-separated events BUTTON@first[-last] (VI frames), buttons
// A B Z START L R DU DD DL DR CU CD CL CR; stick X=n@.. and Y=n@..
// An event for another controller starts with its port: 2:A@10, 3:X=60@0-20
// (those ports count as plugged in).
#ifndef H64_INPUT_SCRIPT_H
#define H64_INPUT_SCRIPT_H

#include "../common/h64_types.h"

struct H64System;

struct H64InputEvent
{
    u32 first, last;
    u16 buttons;
    int port;    // 0..3 (controller 1..4)
    int axis;    // 0 none, 1 X, 2 Y
    int value;
};

struct H64InputScript
{
    H64InputEvent events[256];
    int count;
    u32 ports;   // bit n: the script drives port n + 1 (bit 0 always)
};

// Returns 0, or -1 on a syntax error (logged).
int h64_input_script_parse(H64InputScript *s, const char *text);
// Sets the scripted controllers from the events active at the current VI
// frame, and plugs in the ports the script uses.
void h64_input_script_apply(const H64InputScript *s, H64System *sys);
// The same at VI frame `frame` (the Xbox counts from the launch, as shots=,
// also after loadstate=).
void h64_input_script_apply_at(const H64InputScript *s, H64System *sys, u32 frame);

#endif
