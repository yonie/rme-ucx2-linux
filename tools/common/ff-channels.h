/*
 * ff-channels.h — canonical channel names for the RME Fireface UCX II.
 *
 * Definitions live in ff-channels.c (one TU); other TUs use the externs.
 * IN names verified against the kext's gChannelNames_UCXII_in (0xe060
 * in v3.33) and oscmix's device_ffucxii.c. OUT names 0..19 verified
 * against gChannelNames_UCXII_out (0xe760). OUT slots 20..23 are the
 * four 'Aux-Channels' referenced 4× in the kext's __const section —
 * no user-facing names provided by RME, labelled here as Aux 1..4.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef FF_CHANNELS_H
#define FF_CHANNELS_H

#define FF_IN_CHANNELS  20
#define FF_OUT_CHANNELS 24

extern const char *const ff_in_names[FF_IN_CHANNELS];
extern const char *const ff_out_names[FF_OUT_CHANNELS];
extern const char *const ff_in_short[FF_IN_CHANNELS];   /* max 5 chars */
extern const char *const ff_out_short[FF_OUT_CHANNELS];

#endif /* FF_CHANNELS_H */
