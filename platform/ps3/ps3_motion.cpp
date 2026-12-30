// HarissaCube PS3 Port - how a controller is held and moved
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "ps3_motion.h"

#include <math.h>

/* The console gives 113 per g: x grows when the controller is tilted to the right, y is -1 g when it lies flat, z grows when its front goes up. The gyroscope
 * gives 123 per 90 degrees a second */
static const float ONE_G = 1.0f / 113.0f, ONE_TURN = 1.5707963f / 123.0f;

/* These were found with movements made up on a computer: hands that turn a controller around any axis, shift, tremble and take hold of it in another way */
static const float AHEAD      = 0.02f;                   /* seconds between a reading and what the game makes of it */
static const float FEEL       = 0.285f;                  /* the acceleration as a scale: how far it is off in a hand, g */
static const float FEEL_BEND  = 0.0032f;                 /* and how much more for every rad/s2 of a sudden turn */
static const float UNREST     = 0.046f;                  /* seconds until that is over */
static const float FEEL_OFF   = 0.76f;                   /* and for every g that is felt beside gravity */
static const float DRIFT      = 0.003f;                  /* how fast the angle gets unsure without it, rad2/s */
static const float PAST       = 0.38f;                   /* seconds of the past that one lesson is made of */
static const float LEARN      = 0.0187f;                 /* how well a lesson can fit, g */
static const float LEARN_BEND = 0.0027f;                 /* and how much worse for every rad/s2 */
static const float SHARE      = 0.38f;                   /* what is thought before the first lesson: between a wheel and a pair of scales */
static const float SHARE_WIDE = 0.05f;                   /* and how far off that may be, squared */
static const float BOW_WIDE   = 0.0000132f;              /* the same for the sideways movement */
static const float MORE       = 0.94f;                   /* rad/s to add when the gyroscope is at its end */
static const float OLD        = 0.003f;                  /* how fast lessons are forgotten, 1/s */
static const float FRONT      = 0.6f;                    /* seconds until it is noticed that the front goes up or down */
static const float END_UNREST = 195.0f;                  /* the gyroscope at its end counts as a turn this sudden, rad/s2 */
static const float END_DRIFT  = 3.2f;                    /* and may miss this much, rad/s */
static const float NO_GYRO    = 1.29f;                   /* how fast the angle gets unsure while it is not known which way round the gyroscope is, rad2/s */
static const float DRIFT_MISS = 0.0526f;                 /* and when the lessons do not fit */
static const float MISS_TIME  = 5.25f;                   /* seconds of which that is the mean */
static const float BOW        = -0.001f;                 /* the sensors a centimetre above the point it is turned around */
static const float PULL       = 0.85f;                   /* a jerk upwards, g */
static const float PULL_SIDE  = 0.8f;                    /* and how much more after a movement to the side */
static const float PULL_TURN  = 0.08f;                   /* and for every rad/s of a turn */

static float clamp(float v, float from, float to) { return v < from ? from : v > to ? to : v; }
static float ramp(float v, float from, float to) { return clamp((v - from) / (to - from), 0.0f, 1.0f); }

/* Is the gyroscope at its end? There it goes from rising fast to not rising at all, which no hand does, and always at the same place */
static int at_end(Ps3Motion *m, float g)
{
    const int k = g < 0.0f;
    const float a = fabsf(g), b = fabsf(m->raw[0]), c = fabsf(m->raw[1]);
    if (a > 508.0f) return 1; /* no number is greater */
    if (a > 60.0f && g * m->raw[0] > 0.0f && fabsf(a - b) <= 3.0f && b - (g * m->raw[1] > 0.0f ? c : -c) >= 16.0f)
    {
        if (fabsf(a - m->end[k]) > 5.0f) m->seen[k] = 0;
        m->end[k] += (a - m->end[k]) / (float)(m->seen[k] < 7 ? m->seen[k] + 1 : 8);
        if (m->seen[k] < 1000) m->seen[k]++;
    }
    else if (a > m->end[k] + 12.0f) m->seen[k] = 0; /* it goes on behind that */
    return m->seen[k] >= 3 && a > m->end[k] - 5.0f;
}

/* Where the controller has come to rest, was that what the gyroscope has said? off: what is felt beside gravity, g. turn: radians in this step. bend: rad/s2 */
static void learn(Ps3Motion *m, float x, float off, float turn, float bend, float dt)
{
    const float keep = 1.0f - dt / PAST;
    float *p = m->past, *c = m->wide, e, s, g0, g1;
    p[0] = p[0] * keep + (x - m->x);
    p[1] = p[1] * keep + turn * m->down[2];
    p[2] = p[2] * keep - turn * m->down[1];
    p[3] = p[3] * keep + (bend - m->lastBend);
    /* hands change how they hold it, so what is known gets old */
    c[0] += (SHARE_WIDE - c[0]) * OLD * dt;
    c[1] -= c[1] * OLD * dt;
    c[2] += (BOW_WIDE - c[2]) * OLD * dt;
    e = p[0] - p[1] - p[2] * m->share - p[3] * m->bow;
    s = LEARN * LEARN + LEARN_BEND * LEARN_BEND * m->unrest * m->unrest + off * off;
    m->miss += (clamp(e * e / s, 0.0f, 10.0f) - m->miss) * dt / (MISS_TIME + dt);
    g0 = c[0] * p[2] + c[1] * p[3];
    g1 = c[1] * p[2] + c[2] * p[3];
    s = 1.0f / (s / (4.0f * dt) + g0 * p[2] + g1 * p[3]);
    c[0] -= g0 * g0 * s, c[1] -= g0 * g1 * s, c[2] -= g1 * g1 * s;
    m->share = clamp(m->share + g0 * e * s, -0.5f, 4.0f);
    m->bow = clamp(m->bow + g1 * e * s, -0.02f, 0.02f);
}

void ps3_motion_step(Ps3Motion *m, const int raw[4], float dt)
{
    const float x = (float)(raw[0] - 512) * ONE_G, y = (float)(raw[1] - 512) * ONE_G, z = (float)(raw[2] - 512) * ONE_G, gyro = (float)(raw[3] - 512);
    const float g = sqrtf(x * x + y * y + z * z), felt = x / (g > 0.1f ? g : 0.1f);
    float *n = m->down, off = fabsf(g - 1.0f), turn, bend, works, way, k, s, len, pull, side;
    int end;

    dt = clamp(dt, 0.004f, 0.05f);
    if (m->jerk > 0.0f) m->jerk -= dt;
    if (m->jolt > 0.0f) m->jolt -= dt;
    if (off > 0.6f) m->jolt = 0.23f;
    if (m->calm < PS3_MOTION_CALM)
    {
        m->calm = off < 0.2f ? m->calm + 1 : off < 0.6f && m->calm > 0 ? m->calm - 1 : 0;
        if (g > 0.1f) n[0] = clamp(x / g, -0.98f, 0.98f), n[1] = y / g, n[2] = z / g;
        m->out = m->angle = asinf(n[0]);
        m->felt = felt;
        m->unsure = 0.01f;
        m->x = x;
        m->raw[0] = m->raw[1] = gyro;
        m->share = SHARE, m->bow = BOW;
        m->wide[0] = SHARE_WIDE, m->wide[1] = 0.0f, m->wide[2] = BOW_WIDE;
        return;
    }

    /* the gyroscope: what it says at rest changes with the warmth of the controller */
    end = at_end(m, gyro);
    m->still = fabsf(gyro - m->raw[0]) < 4.0f && fabsf(gyro) < 40.0f && off < 0.06f && fabsf(felt - m->felt) < 0.02f ? m->still + dt : 0.0f;
    m->felt += (felt - m->felt) * dt / (0.25f + dt);
    if (m->still > 0.4f) m->zero += (gyro - m->zero) * dt / (0.3f + dt);
    m->raw[1] = m->raw[0], m->raw[0] = gyro;
    turn = (gyro - m->zero) * ONE_TURN;
    bend = (turn - m->turn) / dt * sqrtf(1.0f + m->share * m->share); /* the turn around the long axis comes on top */
    m->turn = turn;
    m->unrest -= m->unrest * dt / (UNREST + dt);
    if (fabsf(bend) > m->unrest) m->unrest = fabsf(bend);
    if (end && m->unrest < END_UNREST) m->unrest = END_UNREST;

    /* which way round it is in this controller shows as soon as it is turned slowly */
    if (off < 0.15f && m->unrest < 25.0f && fabsf(turn) > 0.15f && n[2] - m->share * n[1] > 0.25f)
        m->agree = clamp(m->agree + 2.0f * turn * clamp(x - m->x, -0.1f, 0.1f), -2.0f, 2.0f);
    works = ramp(fabsf(m->agree), 0.2f, 0.6f);
    if (m->agree < 0.0f) works = -works;
    turn *= works, bend *= works;
    works = fabsf(works);
    s = x - m->bow * bend;
    off = fabsf(sqrtf(s * s + y * y + z * z) - 1.0f); /* what is felt beside gravity and what every turn brings with it */
    learn(m, x, off, 0.5f * (turn + m->lastTurn) * dt, bend, dt);
    m->x = x;
    m->lastBend = bend;
    if (end) turn += turn < 0.0f ? -MORE : MORE; /* it was faster than the gyroscope can say */

    /* so it has been turned: around the axis that sticks out of the buttons, and around the long one with it */
    s = 0.5f * (turn + m->lastTurn) * dt;
    m->lastTurn = turn;
    way = n[2] - m->share * n[1];
    k = n[0];
    n[0] += s * way, n[1] += s * m->share * k, n[2] -= s * k;

    /* and its weight says the same, if it is not moved just now */
    m->unsure += dt * (DRIFT + DRIFT_MISS * m->miss + NO_GYRO * (1.0f - works));
    if (end) m->unsure += END_DRIFT * END_DRIFT * dt * dt * way * way;
    if (m->unsure > 1.0f) m->unsure = 1.0f;
    k = m->unsure / (m->unsure + FEEL * FEEL + FEEL_BEND * FEEL_BEND * m->unrest * m->unrest + FEEL_OFF * FEEL_OFF * off * off);
    m->unsure *= 1.0f - k;
    n[0] = clamp(n[0] + k * (x - m->bow * bend - n[0]), -0.98f, 0.98f);
    k = (1.0f - ramp(off, 0.08f, 0.45f)) * dt / (FRONT + dt);
    n[1] += (y - n[1]) * k, n[2] += (z - n[2]) * k;
    len = sqrtf(n[1] * n[1] + n[2] * n[2]);
    s = sqrtf(1.0f - n[0] * n[0]);
    if (len > 0.01f) n[1] *= s / len, n[2] *= s / len;
    else n[1] = -s, n[2] = 0.0f;
    m->angle = asinf(n[0]);
    m->rate = turn * (n[2] - m->share * n[1]) / s;

    /* it takes a while until the game has read this and its picture is there: it is known where the controller will be a little later. And no hand turns it faster
     * than 900 degrees a second: a game would take such a jump for a jerk */
    m->out += clamp(m->angle + clamp(m->rate * AHEAD, -0.3f, 0.3f) - m->out, -15.7f * dt, 15.7f * dt);

    /* a jerk is what is felt beside gravity, upwards. Turning a controller quickly from side to side feels strong as well, but sideways first of all */
    pull = x * n[0] + y * n[1] + z * n[2] - 1.0f;
    side = fabsf(x * s - (y * n[1] + z * n[2]) * n[0] / s);
    m->side -= m->side * dt / (0.15f + dt);
    if (side > m->side) m->side = side;
    if (pull > PULL + PULL_SIDE * m->side + PULL_TURN * fabsf(m->rate)) m->jerk = 0.23f;
}
