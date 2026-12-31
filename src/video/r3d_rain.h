// Sega Rally 2, RAIN: ENHANCED (not in the original). On FOREST the game lets
// fall a few dozen tiny flat sprites of drops round the camera, more of them
// the further the race goes. With the option on they are taken out, and the
// first of them brings a storm that lasts until the race is over: clouds that
// close over the sky in half a minute, then streaks falling through the world,
// slanting as the camera rushes into them, a darker light, and (r3d.frag) a
// grey sky, wet ground with rings and puddles, lightning. The thunder that
// follows each lightning is heard later the farther it struck (storm_sound.h).
// The cars are wet too (r3d.frag: drops and rivulets on the bodywork), and
// their tyres throw up the water of the road, more of it in a puddle.
#pragma once
#include <vector>

#include "r3d_scene.h"
#include "r3d_world.h"

// The last step of the scene's build (the viewport it adds is not the game's)
void r3d_sr2_rain(R3DScene& out, const std::vector<std::vector<R3DInstance>>& instances);
void r3d_set_sr2_rain(bool enhanced);
// A race about to start (any thread): the storm of the one before is over
void r3d_sr2_rain_new_race();

// For the sound (any thread): how hard it rains now, 0..1, and the thunder of
// the lightnings since the last call (false: no more)
float r3d_sr2_rain_level();
// How wet the ground is, 0..1 (the wheels raise water there, not dust)
float r3d_sr2_wetness();
struct R3DThunder {
    float distance;   // metres
    float pan;        // -1 left .. 1 right
};
bool r3d_sr2_take_thunder(R3DThunder& out);
