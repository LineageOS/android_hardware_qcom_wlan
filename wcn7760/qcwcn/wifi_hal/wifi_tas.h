/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */

#ifndef __WIFI_HAL_TAS_H__
#define __WIFI_HAL_TAS_H__

#include "common.h"
#include "cpp_bindings.h"
#include "qca-vendor_copy.h"
#include <hardware_legacy/wifi_hal.h>

/* ------------------------------------------------------------------ */
/* WifiTasCommand — single command class for all three SAR sub-commands */
/* ------------------------------------------------------------------ */

/*
 * Context struct passed to the per-antenna static callbacks so they can
 * write results back into the command object's storage.
 */
struct TasAntCtx {
    class WifiTasCommand *cmd;
    int                   band;
};

class WifiTasCommand : public WifiVendorCommand
{
public:
    WifiTasCommand(wifi_handle handle, int id, u32 vendor_id, u32 subcmd);
    virtual ~WifiTasCommand() {}

    virtual wifi_error create();
    virtual int handleResponse(WifiEvent &reply);

    void getTasMetrics(wifi_sar_metrics *out) const;
    void getTasPlimit(wifi_sar_power_limit *out) const;
    void setPlimitMode(bool isPlimit) { mIsPlimitMode = isPlimit; }

private:
    wifi_sar_metrics     mSarMetrics;
    wifi_sar_power_limit mSarPlimit;
    bool                 mIsPlimitMode;

    /*
     * Common band-list iterator.
     * Iterates the nested band-list attribute, parses band_index, then calls
     * perBandCb(ctx, band_index, ant_list_nlattr) for each valid band.
     */
    static int iterateBandList(struct nlattr *band_list,
                               int band_max,
                               int band_idx_id,
                               int ant_list_id,
                               void *ctx,
                               void (*perBandCb)(void *, int, struct nlattr *));

    /*
     * Common antenna-list iterator.
     * Iterates the nested antenna-list attribute, parses antenna_index, then
     * calls perAntCb(ctx, ant_index, info_nlattr) for each valid antenna.
     */
    static int iterateAntennaList(struct nlattr *ant_list,
                                  int ant_max,
                                  int ant_idx_id,
                                  int ant_info_id,
                                  void *ctx,
                                  void (*perAntCb)(void *, int, struct nlattr *));

    /* Callbacks for GET_SAR_METRICS */
    static void onMetricsAntenna(void *ctx, int ant, struct nlattr *info_attr);
    static void onMetricsBand(void *ctx, int band, struct nlattr *ant_list);

    /* Callbacks for GET_SAR_CURRENT_PLIMIT */
    static void onPlimitAntenna(void *ctx, int ant, struct nlattr *info_attr);
    static void onPlimitBand(void *ctx, int band, struct nlattr *ant_list);
};

#endif /* __WIFI_HAL_TAS_H__ */
