/*
 * ff-channels.c — canonical channel name tables for the RME Fireface UCX II.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "ff-channels.h"

const char *const ff_in_names[FF_IN_CHANNELS] = {
	"Mic/Line 1", "Mic/Line 2",
	"Inst/Line 3", "Inst/Line 4",
	"Analog 5", "Analog 6", "Analog 7", "Analog 8",
	"SPDIF L", "SPDIF R",
	"AES L",   "AES R",
	"ADAT 1", "ADAT 2", "ADAT 3", "ADAT 4",
	"ADAT 5", "ADAT 6", "ADAT 7", "ADAT 8",
};

const char *const ff_out_names[FF_OUT_CHANNELS] = {
	"Analog 1", "Analog 2", "Analog 3", "Analog 4",
	"Analog 5", "Analog 6",
	"Phones 7", "Phones 8",
	"SPDIF L", "SPDIF R",
	"AES L",   "AES R",
	"ADAT 1", "ADAT 2", "ADAT 3", "ADAT 4",
	"ADAT 5", "ADAT 6", "ADAT 7", "ADAT 8",
	"Aux 1", "Aux 2", "Aux 3", "Aux 4",
};

const char *const ff_in_short[FF_IN_CHANNELS] = {
	"Mic1", "Mic2", "Ins3", "Ins4",
	"An5", "An6", "An7", "An8",
	"SpdL", "SpdR", "AesL", "AesR",
	"Ad1", "Ad2", "Ad3", "Ad4",
	"Ad5", "Ad6", "Ad7", "Ad8",
};

const char *const ff_out_short[FF_OUT_CHANNELS] = {
	"An1", "An2", "An3", "An4", "An5", "An6",
	"Ph7", "Ph8",
	"SpdL", "SpdR", "AesL", "AesR",
	"Ad1", "Ad2", "Ad3", "Ad4",
	"Ad5", "Ad6", "Ad7", "Ad8",
	"Aux1", "Aux2", "Aux3", "Aux4",
};
