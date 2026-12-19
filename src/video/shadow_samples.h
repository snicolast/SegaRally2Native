#pragma once

// Traced sun penumbra in linked views without temporal AA. The shader
// always checks the four rim rays and traces the interior in groups of four.
// Drop a level only under sustained GPU load. Allow ample headroom and a
// longer recovery before spending more rays to avoid flickering between levels.
struct ShadowSamples {
    int rays = 24;
    int pressure = 0;

    void update(double ms, double budget) {
        if (!(budget > 0)) {
            *this = {};
            return;
        }
        if (!(ms > 0 && ms < 200)) return;
        if (ms > budget * 0.90 && rays > 12) {
            pressure = pressure > 0 ? pressure + 1 : 1;
            if (pressure >= 3) {
                rays = rays == 24 ? 16 : 12;
                pressure = 0;
            }
        } else if (ms < budget * 0.70 && rays < 24) {
            pressure = pressure < 0 ? pressure - 1 : -1;
            if (pressure <= -30) {
                rays = rays == 12 ? 16 : 24;
                pressure = 0;
            }
        } else {
            pressure = 0;
        }
    }
};
