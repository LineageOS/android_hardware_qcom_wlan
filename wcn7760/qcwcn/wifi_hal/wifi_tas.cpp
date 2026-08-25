/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */

/*
 * WiFi HAL implementation for the TAS (Time Average SAR) APIs:
 *
 *   wifi_set_sar_boost_mode()  — sets TAS mode (DEFAULT/BOOST/DECREMENT)
 *   wifi_get_sar_metrics()     — gets per-band/per-antenna TX power levels
 *   wifi_get_current_power_limit()  — gets current TX power limit for a scenario
 *
 * All three operations use a single NL80211 vendor command:
 *
 *   QCA_NL80211_VENDOR_SUBCMD_TAS (276):
 *
 *   SET_MODE (TAS_OPERATION=0):
 *     Request:  VENDOR_DATA { OPERATION(u32)=SET_MODE, MODE_VALUE(u32) }
 *     Response: none
 *
 *   GET_METRICS (TAS_OPERATION=1):
 *     Request:  VENDOR_DATA { OPERATION(u32)=GET_METRICS }
 *     Response: VENDOR_DATA {
 *                 BAND_ENTRIES[]
 *                   BAND{ BAND_INDEX, BAND_ANTENNA_LIST[]
 *                     ANTENNA{ ANTENNA_INDEX,
 *                       TX_POWER_LEVEL_INFO{ LEVEL } }
 *                   }
 *                 METRICS_TIME_WINDOW
 *               }
 *
 *   GET_PLIMIT (TAS_OPERATION=2, PLIMIT_SCENARIO present):
 *     Request:  VENDOR_DATA { OPERATION(u32)=GET_PLIMIT, PLIMIT_SCENARIO(u32) }
 *     Response: VENDOR_DATA {
 *                 BAND_ENTRIES[]
 *                   BAND{ BAND_INDEX, BAND_ANTENNA_LIST[]
 *                     ANTENNA{ ANTENNA_INDEX,
 *                       TX_POWER_LEVEL_INFO{ LIMIT_DBM } }
 *                   }
 *               }
 */

#include "sync.h"
#define LOG_TAG "WifiHAL"
#include <utils/Log.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "wifi_tas.h"

/* ------------------------------------------------------------------ */
/* WifiTasCommand — implementation                                     */
/* ------------------------------------------------------------------ */

WifiTasCommand::WifiTasCommand(wifi_handle handle, int id,
                               u32 vendor_id, u32 subcmd)
    : WifiVendorCommand(handle, id, vendor_id, subcmd),
      mIsPlimitMode(false)
{
    memset(&mSarMetrics, 0, sizeof(mSarMetrics));
    memset(&mSarPlimit,  0, sizeof(mSarPlimit));
}

wifi_error WifiTasCommand::create()
{
    wifi_error ret = mMsg.create(NL80211_CMD_VENDOR, 0, 0);
    if (ret != WIFI_SUCCESS)
        return ret;

    ret = mMsg.put_u32(NL80211_ATTR_VENDOR_ID, mVendor_id);
    if (ret != WIFI_SUCCESS)
        return ret;

    return mMsg.put_u32(NL80211_ATTR_VENDOR_SUBCMD, mSubcmd);
}

/* ------------------------------------------------------------------ */
/* Common band/antenna iteration helpers                               */
/* ------------------------------------------------------------------ */

/*
 * iterateBandList — walk a nested band-list attribute and call perBandCb for
 * each entry with a valid band index.
 *
 * @band_list:   top-level nested attribute containing band entries
 * @band_max:    max attribute index for per-band attrs (for nla_parse_nested)
 * @band_idx_id: attribute id carrying the band index (u32)
 * @ant_list_id: attribute id carrying the antenna-list nested attr
 * @ctx:         opaque context forwarded to perBandCb
 * @perBandCb:   called with (ctx, band_index, ant_list_nlattr)
 */
int WifiTasCommand::iterateBandList(struct nlattr *band_list,
                                    int band_max,
                                    int band_idx_id,
                                    int ant_list_id,
                                    void *ctx,
                                    void (*perBandCb)(void *, int, struct nlattr *))
{
    struct nlattr *band_attr;
    int rem_band;

    nla_for_each_nested(band_attr, band_list, rem_band) {
        struct nlattr **tb_band =
            (struct nlattr **)calloc(band_max + 1, sizeof(struct nlattr *));
        if (!tb_band)
            continue;

        if (nla_parse_nested(tb_band, band_max, band_attr, NULL)) {
            free(tb_band);
            continue;
        }

        if (!tb_band[band_idx_id] || !tb_band[ant_list_id]) {
            free(tb_band);
            continue;
        }

        int band = (int)nla_get_u32(tb_band[band_idx_id]);
        if (band < 0 || band >= MAX_SAR_WIFI_BANDS) {
            free(tb_band);
            continue;
        }

        perBandCb(ctx, band, tb_band[ant_list_id]);
        free(tb_band);
    }
    return 0;
}

/*
 * iterateAntennaList — walk a nested antenna-list attribute and call
 * perAntCb for each entry with a valid antenna index.
 *
 * @ant_list:    nested attribute containing antenna entries
 * @ant_max:     max attribute index for per-antenna attrs
 * @ant_idx_id:  attribute id carrying the antenna index (u32)
 * @ant_info_id: attribute id carrying the per-antenna info nested attr
 * @ctx:         opaque context forwarded to perAntCb
 * @perAntCb:    called with (ctx, ant_index, info_nlattr)
 */
int WifiTasCommand::iterateAntennaList(struct nlattr *ant_list,
                                       int ant_max,
                                       int ant_idx_id,
                                       int ant_info_id,
                                       void *ctx,
                                       void (*perAntCb)(void *, int, struct nlattr *))
{
    struct nlattr *ant_attr;
    int rem_ant;

    nla_for_each_nested(ant_attr, ant_list, rem_ant) {
        struct nlattr **tb_ant =
            (struct nlattr **)calloc(ant_max + 1, sizeof(struct nlattr *));
        if (!tb_ant)
            continue;

        if (nla_parse_nested(tb_ant, ant_max, ant_attr, NULL)) {
            free(tb_ant);
            continue;
        }

        if (!tb_ant[ant_idx_id] || !tb_ant[ant_info_id]) {
            free(tb_ant);
            continue;
        }

        int ant = (int)nla_get_u32(tb_ant[ant_idx_id]);
        ALOGI("%s: antenna_idx=%d", __FUNCTION__, ant);
        if (ant < 0 || ant >= MAX_SAR_ANTENNAS_PER_BAND) {
            free(tb_ant);
            continue;
        }

        perAntCb(ctx, ant, tb_ant[ant_info_id]);
        free(tb_ant);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* GET_METRICS callbacks                                               */
/* ------------------------------------------------------------------ */

/*
 * onMetricsAntenna — parse TX_POWER_LEVEL_INFO{} nested attr and store the
 * level in mSarMetrics.tx_power_level[band][ant].
 *
 * @ctx:       TasAntCtx* carrying the WifiTasCommand instance and band index
 * @ant:       antenna index (already range-checked by iterateAntennaList)
 * @info_attr: QCA_WLAN_VENDOR_ATTR_TAS_ANTENNA_TX_POWER_LEVEL_INFO
 */
void WifiTasCommand::onMetricsAntenna(void *ctx, int ant, struct nlattr *info_attr)
{
    TasAntCtx *c = (TasAntCtx *)ctx;
    struct nlattr *tb_info[QCA_WLAN_VENDOR_ATTR_TAS_TX_POWER_LEVEL_INFO_MAX + 1];

    if (nla_parse_nested(tb_info,
                         QCA_WLAN_VENDOR_ATTR_TAS_TX_POWER_LEVEL_INFO_MAX,
                         info_attr, NULL))
        return;

    if (tb_info[QCA_WLAN_VENDOR_ATTR_TAS_TX_POWER_LEVEL_INFO_LEVEL]) {
        c->cmd->mSarMetrics.tx_power_level[c->band][ant] =
            (wifi_tx_power_level)nla_get_u32(
                tb_info[QCA_WLAN_VENDOR_ATTR_TAS_TX_POWER_LEVEL_INFO_LEVEL]);

        ALOGV("%s: band=%d ant=%d level=%d", __FUNCTION__, c->band, ant,
              (int)c->cmd->mSarMetrics.tx_power_level[c->band][ant]);
    }
}

/*
 * onMetricsBand — iterate the per-band antenna list for GET_METRICS.
 *
 * @ctx:      WifiTasCommand* (cast from void*)
 * @band:     band index (already range-checked by iterateBandList)
 * @ant_list: QCA_WLAN_VENDOR_ATTR_TAS_BAND_ANTENNA_LIST
 */
void WifiTasCommand::onMetricsBand(void *ctx, int band, struct nlattr *ant_list)
{
    TasAntCtx actx = { (WifiTasCommand *)ctx, band };

    iterateAntennaList(ant_list,
                       QCA_WLAN_VENDOR_ATTR_TAS_ANTENNA_MAX,
                       QCA_WLAN_VENDOR_ATTR_TAS_ANTENNA_INDEX,
                       QCA_WLAN_VENDOR_ATTR_TAS_ANTENNA_TX_POWER_LEVEL_INFO,
                       &actx, onMetricsAntenna);
}

/* ------------------------------------------------------------------ */
/* GET_PLIMIT callbacks                                                */
/* ------------------------------------------------------------------ */

/*
 * onPlimitAntenna — parse TX_POWER_LEVEL_INFO{} nested attr and store
 * the raw u32 in mSarPlimit.plimit[band][ant].
 *
 * LIMIT_DBM is an IEEE 754 single-precision float encoded in a u32.
 *
 * @ctx:       TasAntCtx* carrying the WifiTasCommand instance and band index
 * @ant:       antenna index (already range-checked by iterateAntennaList)
 * @info_attr: QCA_WLAN_VENDOR_ATTR_TAS_ANTENNA_TX_POWER_LEVEL_INFO
 */
void WifiTasCommand::onPlimitAntenna(void *ctx, int ant, struct nlattr *info_attr)
{
    TasAntCtx *c = (TasAntCtx *)ctx;
    struct nlattr *tb_info[QCA_WLAN_VENDOR_ATTR_TAS_TX_POWER_LEVEL_INFO_MAX + 1];

    if (nla_parse_nested(tb_info,
                         QCA_WLAN_VENDOR_ATTR_TAS_TX_POWER_LEVEL_INFO_MAX,
                         info_attr, NULL))
        return;

    if (tb_info[QCA_WLAN_VENDOR_ATTR_TAS_TX_POWER_LEVEL_INFO_LIMIT_DBM]) {
        uint32_t raw = nla_get_u32(
            tb_info[QCA_WLAN_VENDOR_ATTR_TAS_TX_POWER_LEVEL_INFO_LIMIT_DBM]);
        c->cmd->mSarPlimit.power_limit[c->band][ant] = (float)raw * 0.25f;

        ALOGV("%s: band=%d ant=%d plimit=%.2f dBm", __FUNCTION__,
              c->band, ant, c->cmd->mSarPlimit.power_limit[c->band][ant]);
    }
}

/*
 * onPlimitBand — iterate the per-band antenna list for GET_PLIMIT.
 *
 * @ctx:      WifiTasCommand* (cast from void*)
 * @band:     band index (already range-checked by iterateBandList)
 * @ant_list: QCA_WLAN_VENDOR_ATTR_TAS_BAND_ANTENNA_LIST
 */
void WifiTasCommand::onPlimitBand(void *ctx, int band, struct nlattr *ant_list)
{
    TasAntCtx actx = { (WifiTasCommand *)ctx, band };

    iterateAntennaList(ant_list,
                       QCA_WLAN_VENDOR_ATTR_TAS_ANTENNA_MAX,
                       QCA_WLAN_VENDOR_ATTR_TAS_ANTENNA_INDEX,
                       QCA_WLAN_VENDOR_ATTR_TAS_ANTENNA_TX_POWER_LEVEL_INFO,
                       &actx, onPlimitAntenna);
}

/* ------------------------------------------------------------------ */
/* handleResponse — dispatch by operation mode                         */
/* ------------------------------------------------------------------ */

int WifiTasCommand::handleResponse(WifiEvent &reply)
{
    WifiVendorCommand::handleResponse(reply);

    struct nlattr **tb = reply.attributes();
    struct nlattr *vendor_data = tb[NL80211_ATTR_VENDOR_DATA];
    if (!vendor_data) {
        ALOGE("%s: no VENDOR_DATA in response", __FUNCTION__);
        return NL_SKIP;
    }

    if (mSubcmd == QCA_NL80211_VENDOR_SUBCMD_TAS) {
        struct nlattr *tb_tas[QCA_WLAN_VENDOR_ATTR_TAS_MAX + 1];

        if (nla_parse(tb_tas, QCA_WLAN_VENDOR_ATTR_TAS_MAX,
                      (struct nlattr *)nla_data(vendor_data),
                      nla_len(vendor_data), NULL)) {
            ALOGE("%s: failed to parse TAS attributes", __FUNCTION__);
            return NL_SKIP;
        }

        if (!mIsPlimitMode) {
            /*
             * Metrics mode response:
             *   BAND_ENTRIES[]   — nested array of per-band entries
             *   METRICS_TIME_WINDOW — u32, seconds
             */
            if (tb_tas[QCA_WLAN_VENDOR_ATTR_TAS_BAND_ENTRIES]) {
                iterateBandList(tb_tas[QCA_WLAN_VENDOR_ATTR_TAS_BAND_ENTRIES],
                                QCA_WLAN_VENDOR_ATTR_TAS_BAND_MAX,
                                QCA_WLAN_VENDOR_ATTR_TAS_BAND_INDEX,
                                QCA_WLAN_VENDOR_ATTR_TAS_BAND_ANTENNA_LIST,
                                this, onMetricsBand);
            }

            if (tb_tas[QCA_WLAN_VENDOR_ATTR_TAS_METRICS_TIME_WINDOW]) {
                mSarMetrics.time_window = (int)nla_get_u32(
                    tb_tas[QCA_WLAN_VENDOR_ATTR_TAS_METRICS_TIME_WINDOW]);
                ALOGV("%s: time_window=%d s", __FUNCTION__,
                      mSarMetrics.time_window);
            }
        } else {
            /*
             * Power limit mode response:
             *   BAND_ENTRIES[]   — nested array of per-band entries
             */
            if (tb_tas[QCA_WLAN_VENDOR_ATTR_TAS_BAND_ENTRIES]) {
                iterateBandList(tb_tas[QCA_WLAN_VENDOR_ATTR_TAS_BAND_ENTRIES],
                                QCA_WLAN_VENDOR_ATTR_TAS_BAND_MAX,
                                QCA_WLAN_VENDOR_ATTR_TAS_BAND_INDEX,
                                QCA_WLAN_VENDOR_ATTR_TAS_BAND_ANTENNA_LIST,
                                this, onPlimitBand);
            }
        }
    }

    return NL_SKIP;
}

void WifiTasCommand::getTasMetrics(wifi_sar_metrics *out) const
{
    if (out)
        *out = mSarMetrics;
}

void WifiTasCommand::getTasPlimit(wifi_sar_power_limit *out) const
{
    if (out)
        *out = mSarPlimit;
}

/* ------------------------------------------------------------------ */
/* Helper: common command setup (create, set_iface_id)                 */
/* ------------------------------------------------------------------ */

static wifi_error tas_cmd_setup(WifiTasCommand *cmd,
                                interface_info *ifaceInfo)
{
    wifi_error ret = cmd->create();
    if (ret != WIFI_SUCCESS) {
        ALOGE("%s: create() failed: %d", __FUNCTION__, ret);
        return ret;
    }

    ret = cmd->set_iface_id(ifaceInfo->name);
    if (ret != WIFI_SUCCESS) {
        ALOGE("%s: set_iface_id() failed: %d", __FUNCTION__, ret);
        return ret;
    }

    return WIFI_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Public API implementations                                          */
/* ------------------------------------------------------------------ */

/*
 * wifi_set_sar_boost_mode — Set the TAS mode
 *
 * Sends QCA_NL80211_VENDOR_SUBCMD_TAS (276) with OPERATION=SET_MODE.
 * No response is expected; uses requestEvent() (fire-and-forget).
 */
wifi_error wifi_set_sar_boost_mode(wifi_interface_handle handle,
                                   wifi_sar_boostmode boostmode)
{
    wifi_error ret;
    WifiTasCommand *cmd    = NULL;
    struct nlattr  *nlData = NULL;
    interface_info *ifaceInfo;
    wifi_handle     wifiHandle;

    if (!handle) {
        ALOGE("%s: NULL interface handle", __FUNCTION__);
        return WIFI_ERROR_INVALID_ARGS;
    }

    if ((int)boostmode < SAR_DEFAULT || boostmode > SAR_DECREMENT) {
        ALOGE("%s: invalid boostmode %d", __FUNCTION__, (int)boostmode);
        return WIFI_ERROR_INVALID_ARGS;
    }

    ifaceInfo  = getIfaceInfo(handle);
    wifiHandle = getWifiHandle(handle);

    ALOGD("%s: iface=%s boostmode=%d", __FUNCTION__,
          ifaceInfo ? ifaceInfo->name : "?", (int)boostmode);

    cmd = new WifiTasCommand(wifiHandle, get_requestid(),
                             OUI_QCA,
                             QCA_NL80211_VENDOR_SUBCMD_TAS);
    if (!cmd) {
        ALOGE("%s: failed to allocate command", __FUNCTION__);
        return WIFI_ERROR_OUT_OF_MEMORY;
    }

    ret = tas_cmd_setup(cmd, ifaceInfo);
    if (ret != WIFI_SUCCESS)
        goto cleanup;

    nlData = cmd->attr_start(NL80211_ATTR_VENDOR_DATA);
    if (!nlData) {
        ALOGE("%s: attr_start(VENDOR_DATA) failed", __FUNCTION__);
        ret = WIFI_ERROR_UNKNOWN;
        goto cleanup;
    }

    ret = cmd->put_u32(QCA_WLAN_VENDOR_ATTR_TAS_OPERATION,
                       (u32)QCA_WLAN_TAS_OPERATION_SET_MODE);
    if (ret != WIFI_SUCCESS) {
        ALOGE("%s: put_u32(OPERATION) failed: %d", __FUNCTION__, ret);
        goto cleanup;
    }

    /*
     * Pack QCA_WLAN_VENDOR_ATTR_TAS_MODE_VALUE (u32):
     *   0 = DEFAULT      (default TAS power table)
     *   1 = INCREASE  (default + X dB)
     *   2 = DECREASE  (default - Y dB)
     * wifi_sar_boostmode values align with qca_wlan_tas_mode numerically.
     */
    ret = cmd->put_u32(QCA_WLAN_VENDOR_ATTR_TAS_MODE_VALUE,
                       (u32)boostmode);
    if (ret != WIFI_SUCCESS) {
        ALOGE("%s: put_u32(MODE_VALUE) failed: %d", __FUNCTION__, ret);
        goto cleanup;
    }

    cmd->attr_end(nlData);

    ret = cmd->requestResponse();
    if (ret != WIFI_SUCCESS)
        ALOGE("%s: requestResponse() failed: %d", __FUNCTION__, ret);

cleanup:
    delete cmd;
    return ret;
}

/*
 * wifi_get_sar_metrics — Get per-band/per-antenna TX power levels
 *
 * Sends QCA_NL80211_VENDOR_SUBCMD_TAS (276) with OPERATION=GET_METRICS
 * and parses the nested band/antenna response.
 */
wifi_error wifi_get_sar_metrics(wifi_interface_handle handle,
                                wifi_sar_metrics *metrics)
{
    wifi_error ret;
    WifiTasCommand *cmd    = NULL;
    struct nlattr  *nlData = NULL;
    interface_info *ifaceInfo;
    wifi_handle     wifiHandle;

    if (!handle || !metrics) {
        ALOGE("%s: NULL argument", __FUNCTION__);
        return WIFI_ERROR_INVALID_ARGS;
    }

    ifaceInfo  = getIfaceInfo(handle);
    wifiHandle = getWifiHandle(handle);

    ALOGD("%s: iface=%s", __FUNCTION__,
          ifaceInfo ? ifaceInfo->name : "?");

    cmd = new WifiTasCommand(wifiHandle, get_requestid(),
                             OUI_QCA,
                             QCA_NL80211_VENDOR_SUBCMD_TAS);
    if (!cmd) {
        ALOGE("%s: failed to allocate command", __FUNCTION__);
        return WIFI_ERROR_OUT_OF_MEMORY;
    }

    ret = tas_cmd_setup(cmd, ifaceInfo);
    if (ret != WIFI_SUCCESS)
        goto cleanup;

    nlData = cmd->attr_start(NL80211_ATTR_VENDOR_DATA);
    if (!nlData) {
        ALOGE("%s: attr_start(VENDOR_DATA) failed", __FUNCTION__);
        ret = WIFI_ERROR_UNKNOWN;
        goto cleanup;
    }

    ret = cmd->put_u32(QCA_WLAN_VENDOR_ATTR_TAS_OPERATION,
                       (u32)QCA_WLAN_TAS_OPERATION_GET_METRICS);
    if (ret != WIFI_SUCCESS) {
        ALOGE("%s: put_u32(OPERATION) failed: %d", __FUNCTION__, ret);
        goto cleanup;
    }

    cmd->attr_end(nlData);

    ret = cmd->requestResponse();
    if (ret != WIFI_SUCCESS) {
        ALOGE("%s: requestResponse() failed: %d", __FUNCTION__, ret);
        goto cleanup;
    }

    cmd->getTasMetrics(metrics);
    ALOGD("%s: time_window=%d s", __FUNCTION__, metrics->time_window);

cleanup:
    delete cmd;
    return ret;
}

/*
 * wifi_get_current_power_limit — Get current TAS power limit for a scenario
 *
 * Sends QCA_NL80211_VENDOR_SUBCMD_TAS (276) with OPERATION=GET_PLIMIT and
 * PLIMIT_SCENARIO, then parses the nested band/antenna response.
 *
 * Power limit values are in units of 0.25 dBm encoded as u32.
 */
wifi_error wifi_get_current_power_limit(wifi_interface_handle handle,
                                   wifi_power_scenario scenario,
                                   wifi_sar_power_limit *plimit)
{
    wifi_error ret;
    WifiTasCommand *cmd    = NULL;
    struct nlattr  *nlData = NULL;
    interface_info *ifaceInfo;
    wifi_handle     wifiHandle;

    if (!handle || !plimit) {
        ALOGE("%s: NULL argument", __FUNCTION__);
        return WIFI_ERROR_INVALID_ARGS;
    }

    ifaceInfo  = getIfaceInfo(handle);
    wifiHandle = getWifiHandle(handle);

    ALOGD("%s: iface=%s scenario=%d", __FUNCTION__,
          ifaceInfo ? ifaceInfo->name : "?", (int)scenario);

    cmd = new WifiTasCommand(wifiHandle, get_requestid(),
                             OUI_QCA,
                             QCA_NL80211_VENDOR_SUBCMD_TAS);
    if (!cmd) {
        ALOGE("%s: failed to allocate command", __FUNCTION__);
        return WIFI_ERROR_OUT_OF_MEMORY;
    }

    cmd->setPlimitMode(true);

    ret = tas_cmd_setup(cmd, ifaceInfo);
    if (ret != WIFI_SUCCESS)
        goto cleanup;

    nlData = cmd->attr_start(NL80211_ATTR_VENDOR_DATA);
    if (!nlData) {
        ALOGE("%s: attr_start(VENDOR_DATA) failed", __FUNCTION__);
        ret = WIFI_ERROR_UNKNOWN;
        goto cleanup;
    }

    ret = cmd->put_u32(QCA_WLAN_VENDOR_ATTR_TAS_OPERATION,
                       (u32)QCA_WLAN_TAS_OPERATION_GET_PLIMIT);
    if (ret != WIFI_SUCCESS) {
        ALOGE("%s: put_u32(OPERATION) failed: %d", __FUNCTION__, ret);
        goto cleanup;
    }

    /*
     * Pack QCA_WLAN_VENDOR_ATTR_TAS_PLIMIT_SCENARIO (u32).
     * Valid values: enum qca_wlan_power_scenario (0..33).
     */
    ret = cmd->put_u32(QCA_WLAN_VENDOR_ATTR_TAS_PLIMIT_SCENARIO,
                       (u32)scenario);
    if (ret != WIFI_SUCCESS) {
        ALOGE("%s: put_u32(PLIMIT_SCENARIO) failed: %d", __FUNCTION__, ret);
        goto cleanup;
    }

    cmd->attr_end(nlData);

    ret = cmd->requestResponse();
    if (ret != WIFI_SUCCESS) {
        ALOGE("%s: requestResponse() failed: %d", __FUNCTION__, ret);
        goto cleanup;
    }

    cmd->getTasPlimit(plimit);

cleanup:
    delete cmd;
    return ret;
}
