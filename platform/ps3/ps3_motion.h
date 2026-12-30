// HarissaCube PS3 Port - how a controller is held and moved
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#ifndef PS3_MOTION_H
#define PS3_MOTION_H

/* What the four sensors of a controller say, made into what a player does with it: turning it like a wheel, and jerking it up.
 *
 * The acceleration alone cannot tell them apart. Whoever turns a controller quickly moves it as well, and moving it to the right feels just like tilting it to
 * the left. The gyroscope does not feel that, but it feels only a part of the turn: the one around the axis that sticks out of the buttons. How much is left
 * depends on how the hands turn it, like a wheel or more like a pair of scales, and nobody can know that before. So this is learned: where the controller comes
 * to rest the weight says how far it has been turned, and that has to be what the gyroscope has said by then. In the same way it is learned how much the sensors
 * are moved sideways with every turn. */
struct Ps3Motion
{
    float down[3];              /* where down is for the controller: to its right, out of its buttons (-1 when it lies flat), to the player (1 when its front points up) */
    float angle, rate;          /* turned to the right, radians, and how fast */
    float out;                  /* what a game is to get: a little ahead, and never with a jump */
    float unsure;               /* how far the angle may be wrong, squared */
    float jerk;                 /* seconds for which a jerk upwards still counts */
    float jolt;                 /* and one in any direction, for games that want the remote shaken */
    int calm;                   /* readings that fit a controller in a hand: one without sensors never gives them */

    float zero, still, felt;    /* the gyroscope: what it says when nothing turns, and for how many seconds nothing has moved */
    float agree;                /* > 0: it turns the way the tilt does, < 0: the other way round, close to 0: not known yet */
    float raw[2], x;            /* the gyroscope's last two readings and the last sideways acceleration */
    float end[2];               /* where it ends, to both sides: that is at 100 degrees a second in some controllers */
    int seen[2];                /* so often it has been seen there */
    float turn, lastTurn, lastBend;
    float unrest;               /* how suddenly it was turned lately: then the acceleration says little about the weight */
    float side;                 /* how hard it was moved sideways lately, g */

    float share;                /* what is learned: how much it turns around its long axis for every turn around the one the gyroscope feels, */
    float bow;                  /* and how much is felt sideways, g for a rad/s2 */
    float wide[3];              /* how far the two may be wrong: squared, and the first times the second */
    float past[4];              /* the last moments: what was felt sideways, what the gyroscope has explained of it, and what the two are for */
    float miss;                 /* how badly they have explained it */
};

enum { PS3_MOTION_CALM = 20 };

/* raw: x, y, z, gyroscope as the console gives them, 512 = nothing. dt: seconds since the last reading */
void ps3_motion_step(Ps3Motion *m, const int raw[4], float dt);
inline int ps3_motion_works(const Ps3Motion *m) { return m->calm >= PS3_MOTION_CALM; }

#endif
