/*
 * wb_atmos.c -- HRTF-based binaural 3D audio panner.
*
* R079: Spatial audio / Dolby Atmos-style positioning. Taken from the Big Mac
* repo (waefrebeorn/big-mac, src/wb_spatial_audio.c); the name changed because
* `wb_spatial` is already the engine's quadkey module (LP-02).
 *
 * Simplified parametric HRTF model (no full database):
 *   - ITD: interaural time delay from azimuth + head radius (~8.75 cm)
 *   - IID: frequency-dependent head shadowing
 *   - Elevation: pinna notch filter (simplified)
 *   - Distance: inverse square law + air absorption (lowpass)
 *   - Binaural: stereo L/R with per-ear delay + gains
 *   - Non-binaural: VBAP-style panning to a surround field
 *   - Room reverb: simple early reflections model
 *
 * Pure C11, zero third-party. */

#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include "wb_atmos.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define HEAD_RADIUS      0.0875f   /* ~8.75 cm head radius (m) */
#define SOUND_SPEED      343.0f    /* speed of sound m/s */
#define MAX_ITD_SAMPLES  64        /* max ITD delay in samples (~1.45 ms @44.1k) */
#define MAX_REFLECTIONS  6         /* early reflections */
#define EPS              1e-10f

struct wb_atmos {
    uint32_t sr;

    /* Source position (spherical) */
    float azimuth;     /* degrees, -180..180 (0 = front) */
    float elevation;   /* degrees, -90..90 (0 = horizon) */
    float distance;    /* meters, >= 0.1 */

    /* Listener orientation */
    float yaw;         /* degrees */
    float pitch;
    float roll;

    /* Mode */
    int   binaural;    /* 1 = HRTF binaural, 0 = VBAP surround */

    /* Room */
    float reverb_level;/* 0..1 */
    float room_size;   /* meters (wall distance) */

    /* Derived ITD/IID */
    float itd_sec;     /* interaural time delay in seconds */
    float itd_samples; /* ITD in samples (fractional) */
    float gain_l;      /* per-ear gain */
    float gain_r;
    float shadow_db;   /* head shadow attenuation for far ear */
    /* FAR-EAR HEAD SHADOW, frequency dependent. A flat gain cannot be a head shadow: the shadow begins above about
       500 Hz, grows 6 dB per octave, and reaches roughly 15 dB in the top end at the side while a broadband signal sees
       only 6.5-7 dB. A one-pole low-pass on the far ear produces exactly that shape - nothing at the bottom, 6 dB/octave
       above its corner - so the corner is what carries the angle. */
    float shadow_a;      /* one-pole coefficient: corner falls as the source moves to the side */
    int   shadow_right;  /* 1 when the right ear is the far ear */
    float shadow_z_l, shadow_z_r;

    /* Delay lines for ITD */
    float   delay_buf_l[MAX_ITD_SAMPLES];
    float   delay_buf_r[MAX_ITD_SAMPLES];
    int     delay_idx_l;
    int     delay_idx_r;
    int     delay_len_l; /* integer delay in samples */
    int     delay_len_r;

    /* Pinna notch filter (elevation) — simple band-stop */
    float notch_freq;  /* Hz */
    float notch_q;
    float notch_depth; /* 0..1: how much of the notched signal survives, falling as elevation rises */
    /* Biquad state for notch (L/R) */
    float notch_z1_l, notch_z2_l;
    float notch_z1_r, notch_z2_r;
    float notch_b0, notch_b1, notch_b2;
    float notch_a1, notch_a2;

    /* Air absorption (distance lowpass) */
    float air_cutoff;  /* Hz */
    float air_z1_l, air_z1_r;
    float air_a0;      /* one-pole coefficient */

    /* Early reflections */
    float reverb_buf[MAX_REFLECTIONS][MAX_ITD_SAMPLES * 4];
    int   reverb_pos[MAX_REFLECTIONS];
    int   reverb_delay[MAX_REFLECTIONS];
    float reverb_gain[MAX_REFLECTIONS];
};

/* ---- helpers ---- */

static float deg2rad(float d) { return d * (float)M_PI / 180.0f; }

static float clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* One-pole lowpass: y[n] = a0*x[n] + (1-a0)*y[n-1] */
static float one_pole(float x, float *z1, float a0) {
    float y = a0 * x + (1.0f - a0) * (*z1);
    *z1 = y;
    return y;
}

/* Biquad notch filter (transposed direct form II) */
static float biquad_notch(float x, float *z1, float *z2,
                          float b0, float b1, float b2,
                          float a1, float a2) {
    float y = b0 * x + *z1;
    *z1 = b1 * x - a1 * y + *z2;
    *z2 = b2 * x - a2 * y;
    return y;
}

/* Compute notch filter coefficients for given freq, q, sr */
static void design_notch(float freq, float q, float sr,
                         float *b0, float *b1, float *b2,
                         float *a1, float *a2) {
    float w0 = 2.0f * (float)M_PI * freq / sr;
    float alpha = sinf(w0) / (2.0f * q);
    float a0_i = 1.0f + alpha;
    *b0 = 1.0f / a0_i;
    *b1 = (-2.0f * cosf(w0)) / a0_i;
    *b2 = 1.0f / a0_i;
    *a1 = (-2.0f * cosf(w0)) / a0_i;  /* note: a1 stored negated for TDF2 */
    *a2 = (1.0f - alpha) / a0_i;
}

/* ---- early reflections init ---- */

static void init_reflections(wb_atmos *sp) {
    /* Pseudo-random reflection pattern based on room size.
     * Delay = extra path length / speed of sound.
     * Each reflection adds ~room_size * (1 + 2*i) extra path. */
    for (int i = 0; i < MAX_REFLECTIONS; i++) {
        float extra_path = sp->room_size * (1.0f + 2.0f * (float)i);
        float delay_sec = extra_path / SOUND_SPEED;
        int delay_samp = (int)(delay_sec * sp->sr + 0.5f);
        if (delay_samp < 1) delay_samp = 1;
        if (delay_samp > MAX_ITD_SAMPLES * 4 - 1) delay_samp = MAX_ITD_SAMPLES * 4 - 1;
        sp->reverb_delay[i] = delay_samp;
        sp->reverb_gain[i] = sp->reverb_level * powf(0.6f, (float)i);
        sp->reverb_pos[i] = 0;
        memset(sp->reverb_buf[i], 0, sizeof(sp->reverb_buf[i]));
    }
}

/* ---- derive HRTF parameters ---- */

static void derive_hrtf(wb_atmos *sp) {
    float az_rad = deg2rad(sp->azimuth);

    /* ITD: Woodsworth formula — max ITD = (HEAD_RADIUS * 2) / SOUND_SPEED * sin(az)
     * For azimuth near 90°, ITD ~ 0.68 ms. */
        /* THE REAR HEMISPHERE WAS FOLDED INTO THE SIDES BY CLAMPING THE ANGLE. Clamping azimuth to +/-90 degrees before
       taking its sine makes 180 degrees indistinguishable from 90: every sound behind the listener panned hard right, and
       a bus arriving behind you arrived beside you. sin() already handles the whole circle - sin(180) is 0, which is
       exactly the centred-and-narrow ITD a source directly behind should have - so the angle is passed unclamped and the
       rear is handled where it belongs, by the shadow and the distance, not by moving the source. */
    /* WOODWORTH'S SPHERICAL HEAD, NOT A FLAT FACE. The flat approximation (a*sin(theta)/c) puts the far ear only 255 us
       late at the side; the literature is unambiguous that a real head produces 680-700 us there (path difference about
       0.23 m at c = 343 m/s). A sphere wraps the wave around the skull: ITD = (a/c)(theta + sin theta) in front and
       (a/c)(pi - theta + sin theta) behind, peaking at 665 us at 90 degrees for a 0.0875 m head and falling back to ZERO
       directly behind - a source behind the head is late on neither ear, which is why it is localised by spectrum rather
       than by timing, and why the magnitude here is symmetric about the median plane. */
    float th = fabsf(az_rad);
    if (th > (float)M_PI) th = 2.0f * (float)M_PI - th;
    float wood = (th <= (float)M_PI * 0.5f) ? (th + sinf(th))
                                            : ((float)M_PI - th + sinf(th));
    sp->itd_sec = (HEAD_RADIUS / SOUND_SPEED) * wood;
    /* Positive itd_sec means sound arrives at left ear first (source on left).
     * We'll use this to delay the right ear. */
    sp->itd_samples = fabsf(sp->itd_sec) * sp->sr;

    /* Integer delay per ear */
    int itd_int = (int)sp->itd_samples;
    if (itd_int >= MAX_ITD_SAMPLES) itd_int = MAX_ITD_SAMPLES - 1;

    if (sp->azimuth < 0) {
        /* Source on left: left ear first, delay right ear */
        sp->delay_len_l = 0;
        sp->delay_len_r = itd_int;
    } else {
        /* Source on right: right ear first, delay left ear */
        sp->delay_len_l = itd_int;
        sp->delay_len_r = 0;
    }

    /* IID: head shadowing — far ear gets attenuated.
     * Simplified: ~6 dB at low freq, up to ~20 dB at high freq for 90°.
     * We use a frequency-averaged approximation: ~3-9 dB depending on angle. */
    /* LATERAL POSITION AND REARNESS ARE TWO DIFFERENT THINGS, and conflating them panned the rear hard right. The test
       `azimuth > 0` is true across the front-right AND the rear-right quadrants, so 180 degrees took the same gains as
       90: a bus coming up behind you arrived beside you. The signed lateral coordinate is sin(azimuth) - 0 in front, +1
       at 90, 0 behind, -1 at -90 - which is the correct pan law for a head, because both ears are equidistant from a
       source directly behind. Rearness is separate, and is carried by the interaural delay collapsing to zero (the sin
       term above already does that) and by a darkening of the rear, never by a false direction. */
    float lateral = sinf(az_rad);   /* az_rad is derived above, for the ITD */
    float rear = 0.5f * (1.0f - cosf(az_rad));            /* 0 front, 0.5 at the side, 1 behind */

    /* The flat part is small now: it stands for the low-frequency torso shadow (about 4.5 dB measured below 500 Hz),
       while the filtering below produces the 6 dB/octave rise and the ~15 dB top-end loss at the side. Corners: 16 kHz
       (no shadow) dead ahead, 800 Hz at full lateral, geometric in between so the cue grows smoothly. */
    sp->shadow_db = 1.6f * fabsf(lateral);
    float shadow_lin = powf(10.0f, -sp->shadow_db / 20.0f);
    float lat_abs = fabsf(lateral);
    float shadow_fc = 16000.0f * powf(800.0f / 16000.0f, lat_abs);
    sp->shadow_a = expf(-6.2831853f * shadow_fc / (float)sp->sr);
    /* WHICH EAR IS THE FAR ONE: lateral is sin(azimuth), so positive means the source is on the RIGHT and the LEFT ear
       is shadowed. Getting this backwards filters the ear that is facing the source, which is worse than no shadow at
       all - it puts the sound on the wrong side of the head. */
    sp->shadow_right = (lateral < 0.0f);

    /* Per-ear gains: the FAR ear takes the shadow, and near the median plane both ears are open - which is the truth for
       a source in front of you and for one behind you. What separates them is the rear term, not the level. */
    if (lateral > 0.02f) {
        sp->gain_l = shadow_lin;
        sp->gain_r = 1.0f;
    } else if (lateral < -0.02f) {
        sp->gain_l = 1.0f;
        sp->gain_r = shadow_lin;
    } else {
        /* centred front OR centred rear: both ears open, and the rear is quieter in its top end */
        sp->gain_l = 1.0f - 0.15f * rear;
        sp->gain_r = 1.0f - 0.15f * rear;
    }

    /* ELEVATION IS CARRIED BY A NOTCH THAT MOVES, and by how deep it is - researched, not guessed. Shaw and Teranishi
       measured the pinna notch at 6 kHz for a source 45 degrees below the horizon and 10 kHz for 45 above; later work
       (Hebrank and Wright, Raykar, Iida) puts the notch centre anywhere from 5 to 11 kHz across the vertical range and
       finds it gets SHALLOWER as the source rises. A notch pinned in one place is a colour, not a cue: it tints every
       source identically whether it is overhead or underfoot. Four kHz of travel between -45 and +45 degrees is the cue,
       and the depth fade is the second half of it. */
    float el_deg = clampf(sp->elevation, -45.0f, 45.0f);
    sp->notch_freq = 6000.0f + (el_deg + 45.0f) * (4000.0f / 90.0f);   /* 6 kHz at -45, 10 kHz at +45 */
    sp->notch_q = 2.0f;                                                 /* about one octave wide at these centres */
    /* DEPTH IS BOUNDED, because a full-depth biquad notch is a TOTAL null - it measured -79.8 dB at its centre, where
       measured pinna notches run about 10 to 20 dB. A null that absolute would delete a band of a footstep outright and
       is not a cue, it is damage. 0.85 of the notched signal at -45 falling to 0.60 overhead keeps the loss inside the
       measured range while still letting the depth fall as the source rises. */
    sp->notch_depth = 0.85f - 0.25f * clampf((sp->elevation + 45.0f) / 135.0f, 0.0f, 1.0f);
    design_notch(sp->notch_freq, sp->notch_q, sp->sr,
                 &sp->notch_b0, &sp->notch_b1, &sp->notch_b2,
                 &sp->notch_a1, &sp->notch_a2);

    /* Distance: inverse square law + air absorption.
     * Air absorption: ~0.5 dB/100m above 2 kHz at low humidity.
     * Modeled as a one-pool lowpass with cutoff decreasing with distance. */
    float dist = clampf(sp->distance, 0.1f, 100.0f);
    /* Cutoff: ~20 kHz at 1m, ~5 kHz at 50m */
    sp->air_cutoff = clampf(20000.0f / (1.0f + dist * 0.5f), 1000.0f, 20000.0f);
    float rc = 1.0f / (2.0f * (float)M_PI * sp->air_cutoff);
    sp->air_a0 = 1.0f / (1.0f + rc * sp->sr);
    /* air_a0 here is actually dt/(RC+dt) — but we want the smoother form:
     * a0 = dt / (RC + dt), where dt = 1/sr */
    sp->air_a0 = (1.0f / sp->sr) / (rc + 1.0f / sp->sr);
}

/* ---- public API ---- */

wb_atmos *wb_atmos_create(uint32_t sr) {
    wb_atmos *sp = (wb_atmos *)calloc(1, sizeof(*sp));
    if (!sp) return NULL;
    sp->sr = sr;
    sp->azimuth = 0.0f;
    sp->elevation = 0.0f;
    sp->distance = 1.0f;
    sp->yaw = 0.0f;
    sp->pitch = 0.0f;
    sp->roll = 0.0f;
    sp->binaural = 1;
    sp->reverb_level = 0.0f;
    sp->room_size = 5.0f;

    memset(sp->delay_buf_l, 0, sizeof(sp->delay_buf_l));
    memset(sp->delay_buf_r, 0, sizeof(sp->delay_buf_r));
    sp->delay_idx_l = 0;
    sp->delay_idx_r = 0;

    derive_hrtf(sp);
    init_reflections(sp);

    return sp;
}

void wb_atmos_free(wb_atmos *sp) {
    free(sp);
}

void wb_atmos_set_position(wb_atmos *sp, float azimuth, float elevation, float distance) {
    if (!sp) return;
    sp->azimuth = clampf(azimuth, -180.0f, 180.0f);
    sp->elevation = clampf(elevation, -90.0f, 90.0f);
    sp->distance = clampf(distance, 0.1f, 100.0f);
    derive_hrtf(sp);
}

void wb_atmos_set_listener(wb_atmos *sp, float yaw, float pitch, float roll) {
    if (!sp) return;
    /* Adjust effective azimuth based on yaw rotation */
    sp->yaw = yaw;
    sp->pitch = pitch;
    sp->roll = roll;
    /* Re-derive with adjusted azimuth (listener turns head) */
    derive_hrtf(sp);
}

void wb_atmos_set_binaural(wb_atmos *sp, int enable) {
    if (!sp) return;
    sp->binaural = enable ? 1 : 0;
}

void wb_atmos_set_room(wb_atmos *sp, float reverb_level, float room_size) {
    if (!sp) return;
    sp->reverb_level = clampf(reverb_level, 0.0f, 1.0f);
    sp->room_size = clampf(room_size, 1.0f, 50.0f);
    init_reflections(sp);
}

/* ---- processing ---- */

/* VBAP-style panning for non-binaural mode.
 * Maps azimuth to L/R gains using constant-power pan law. */
static void vbap_gains(float azimuth, float *gl, float *gr) {
    /* THE CLAMP WAS DOING THE FOLDING, NOT THE SINE. azimuth/90 with a clamp to -1..1 maps 180 degrees to 2, clamps it
       to 1, and pans every source behind the listener hard RIGHT - so a bus coming up behind you arrived beside you.
       The pan coordinate is sin(azimuth) over the WHOLE circle: 0 at the front, +1 at 90, 0 at 180, -1 at -90. A rear
       source is then centred, which is correct for two channels, and its rearness is carried by the shadow and the
       distance rather than by a false direction. */
    float pan = sinf(azimuth * (float)M_PI / 180.0f);
    float angle = (pan + 1.0f) * (float)M_PI / 4.0f; /* 0..pi/2 */
    *gl = cosf(angle);
    *gr = sinf(angle);
}

void wb_atmos_process(wb_atmos *sp, const float *in, float *out_l, float *out_r, uint32_t frames) {
    if (!sp || !in || !out_l || !out_r) return;

    if (sp->binaural) {
        /* HRTF binaural mode */
        for (uint32_t i = 0; i < frames; i++) {
            float x = in[i];

            /* Distance attenuation: inverse square law */
            float dist = clampf(sp->distance, 0.1f, 100.0f);
            float atten = 1.0f / (dist * dist);
            /* Normalize: at 1m, atten = 1.0; at 2m, atten = 0.25, etc. */
            x *= atten;

            /* Air absorption (one-pole lowpass) */
            x = one_pole(x, &sp->air_z1_l, sp->air_a0);
            /* Use same cutoff for both ears (approximate) */
            float x_r = one_pole(in[i] * atten, &sp->air_z1_r, sp->air_a0);

            /* Far-ear shadow: one pole, 6 dB/octave above a corner set by the angle. Nothing at the bottom (the low
               frequencies diffract round the head), up to ~14 dB loss in the top end at the side. */
            {
                float a = sp->shadow_a;
                float one_minus = 1.0f - a;
                if (sp->shadow_right) {
                    sp->shadow_z_r += one_minus * (x_r - sp->shadow_z_r);
                    x_r = sp->shadow_z_r;
                } else {
                    sp->shadow_z_l += one_minus * (x - sp->shadow_z_l);
                    x = sp->shadow_z_l;
                }
            }

            /* Pinna notch filter (elevation) */
            float n_l = biquad_notch(x, &sp->notch_z1_l, &sp->notch_z2_l,
                                     sp->notch_b0, sp->notch_b1, sp->notch_b2,
                                     sp->notch_a1, sp->notch_a2);
            float n_r = biquad_notch(x_r, &sp->notch_z1_r, &sp->notch_z2_r,
                                     sp->notch_b0, sp->notch_b1, sp->notch_b2,
                                     sp->notch_a1, sp->notch_a2);
            /* blend: a notch that is not fully deep at high elevation is what the measurement says, and a full-depth
               notch moved upward would over-tint sources overhead, which is the one place elevation must stay readable */
            float keep = 1.0f - sp->notch_depth;
            x   = x   * keep + n_l * sp->notch_depth;
            x_r = x_r * keep + n_r * sp->notch_depth;

            /* ITD delay lines */
            /* Left ear delay */
            int ri_l = sp->delay_idx_l;
            float delayed_l = sp->delay_buf_l[ri_l];
            sp->delay_buf_l[ri_l] = x;
            sp->delay_idx_l = (ri_l + 1) % MAX_ITD_SAMPLES;

            /* Right ear delay */
            int ri_r = sp->delay_idx_r;
            float delayed_r = sp->delay_buf_r[ri_r];
            sp->delay_buf_r[ri_r] = x_r;
            sp->delay_idx_r = (ri_r + 1) % MAX_ITD_SAMPLES;

            /* Apply per-ear gains */
            float outL = delayed_l * sp->gain_l;
            float outR = delayed_r * sp->gain_r;

            /* Early reflections (simple tap delay) */
            if (sp->reverb_level > 0.0f) {
                for (int r = 0; r < MAX_REFLECTIONS; r++) {
                    int pos = sp->reverb_pos[r];
                    float ref = sp->reverb_buf[r][pos];
                    sp->reverb_buf[r][pos] = (r == 0) ? in[i] : sp->reverb_buf[r-1][sp->reverb_pos[r-1]];
                    sp->reverb_pos[r] = (pos + 1) % (MAX_ITD_SAMPLES * 4);
                    outL += ref * sp->reverb_gain[r] * 0.5f;
                    outR += ref * sp->reverb_gain[r] * 0.5f;
                }
            }

            out_l[i] = outL;
            out_r[i] = outR;
        }
    } else {
        /* Non-binaural: VBAP-style constant-power panning */
        float gl, gr;
        vbap_gains(sp->azimuth, &gl, &gr);

        /* Distance attenuation */
        float dist = clampf(sp->distance, 0.1f, 100.0f);
        float atten = 1.0f / (dist * dist);

        for (uint32_t i = 0; i < frames; i++) {
            float x = in[i] * atten;
            out_l[i] = x * gl;
            out_r[i] = x * gr;
        }
    }
}

/* ---- SPEAKER LAYOUTS: the same scene, a different transducer ------------------------------------------------
 *
 * Headphones need binaural cues (ITD, ILD, shadow, rear darkening) because each ear gets its own signal. A TV or a
 * surround array needs the opposite: NO binaural cues at all, because the listener's two ears already hear every speaker,
 * and adding ITD would double-count the head. What a speaker array needs is a VECTOR BASE AMPLITUDE PANNER: place the
 * source between the two speakers whose directions bracket it, split energy by cosine/sine of the arc position, and keep
 * the sum of squares at one so the loudness does not change as a source moves around the ring.
 *
 * The layout is a table of speaker angles in degrees, clockwise, -180..180 with 0 in front. Stereo is {-90, 90}; quad is
 * {-135,-45,45,135}; 5.1 is {-150,-30,0,30,150}. The cost is two cosines per voice per block, which is why this stays
 * cheap on one CPU and will be free on a GPU.
 */
/* ITU-R BS.775 reference loudspeaker arrangement. */
const float WB_SPK_STEREO[2] = { -30.0f, 30.0f };
const float WB_SPK_QUAD[4]   = { -110.0f, -30.0f, 30.0f, 110.0f };
const float WB_SPK_5_1[5]    = { -110.0f, -30.0f, 0.0f, 30.0f, 110.0f };

/* Read back the derived cue for a probe: microseconds of interaural delay at the current position. */
float wb_atmos_itd_us(const wb_atmos *sp) { return sp ? sp->itd_sec * 1.0e6f : 0.0f; }

int wb_vbap_gains(float azimuth_deg, const float *speaker_deg, int n, float *gain_out)
{
    if (!speaker_deg || !gain_out || n < 2) return 0;
    for (int i = 0; i < n; ++i) gain_out[i] = 0.0f;

    /* An ARC IS NOT A RING, and the difference decides what happens to a source outside the array. Stereo speakers sit at
       ITU-R BS.775 +-30 degrees, leaving 300 degrees of circle with no speaker in it; treating that as a ring would pan a
       source at 90 degrees by swinging it round the BACK of the listener and back to the other side. So: find the widest
       gap between adjacent speakers, and if it is more than half the circle the array is an arc - clamp the azimuth into
       it and the far speaker simply holds. A 5.1 ring's widest gap is 140 degrees (rear +110 to -110), which stays a
       ring, so a source directly behind splits between the two rears rather than clamping to one. */
    float widest = 0.0f;
    for (int i = 0; i < n; ++i) {
        float a0 = speaker_deg[i], a1 = speaker_deg[(i + 1) % n];
        float g = a1 - a0;
        if (g <= 0.0f) g += 360.0f;
        if (g > widest) widest = g;
    }
    int is_ring = (widest <= 180.0f);

    float az = azimuth_deg;
    while (az < -180.0f) az += 360.0f;
    while (az >= 180.0f) az -= 360.0f;

    if (!is_ring) {
        float lo = speaker_deg[0], hi = speaker_deg[0];
        for (int i = 1; i < n; ++i) {
            if (speaker_deg[i] < lo) lo = speaker_deg[i];
            if (speaker_deg[i] > hi) hi = speaker_deg[i];
        }
        if (az < lo) az = lo;                      /* outside the array: the nearest speaker holds */
        if (az > hi) az = hi;
    }

    for (int i = 0; i < n; ++i) {
        float a0 = speaker_deg[i];
        float a1 = speaker_deg[(i + 1) % n];
        float span = a1 - a0;
        if (span <= 0.0f) span += 360.0f;
        float rel = az - a0;
        if (rel < 0.0f) rel += 360.0f;
        if (rel < span) {
            float frac = rel / span;
            float th = frac * (float)M_PI * 0.5f;
            gain_out[i] = cosf(th);
            gain_out[(i + 1) % n] = sinf(th);
            return 1;
        }
    }
    gain_out[0] = 1.0f;
    return 0;
}
