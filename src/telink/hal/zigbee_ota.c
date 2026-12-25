#pragma pack(push, 1)
#include "tl_common.h"
#include "zcl_include.h"
#include "ota.h"
#pragma pack(pop)

#include "telink_size_t_hack.h"

#include "hal/zigbee_ota.h"
#include "telink_zigbee_hal.h"
#include "version_cfg.h"

// Forward declarations

void ota_process_msg_callback(u8 evt, u8 status);

// ota data structs

ota_preamble_t ota_preamble = {
    .fileVer          = FILE_VERSION,
    .imageType        = IMAGE_TYPE,
    .manufacturerCode = MANUFACTURER_CODE_TELINK,
};

ota_callBack_t ota_callback = {
    ota_process_msg_callback,
};

// The SDK broadcasts its search for an OTA server and uses the first answer.
// Some routers, such as the Aqara lumi.dimmer.rcbac1, also answer. Thus, ask
// only the coordinator. The linker option --wrap sends the SDK call here.
zdo_status_t __real_zb_zdoMatchDescReq(u16 dstNwkAddr,
                                       zdo_match_descriptor_req_t *pReq,
                                       u8 *seqNo, zdo_callback indCb);

zdo_status_t __wrap_zb_zdoMatchDescReq(u16 dstNwkAddr,
                                       zdo_match_descriptor_req_t *pReq,
                                       u8 *seqNo, zdo_callback indCb) {
    if (pReq->num_in_clusters == 1 && pReq->num_out_clusters == 0 &&
        pReq->cluster_list[0] == ZCL_CLUSTER_OTA) {
        dstNwkAddr              = 0x0000;
        pReq->nwk_addr_interest = 0x0000;
    }
    return __real_zb_zdoMatchDescReq(dstNwkAddr, pReq, seqNo, indCb);
}

void hal_ota_cluster_setup(hal_zigbee_cluster *cluster) {
    if (cluster == NULL) {
        return;
    }
    cluster->cluster_id = ZCL_CLUSTER_OTA;
    cluster->is_server  = 0;
    // Attrs are managed by SDK internally
}

void ota_process_msg_callback(u8 evt, u8 status) {
    if (evt == OTA_EVT_COMPLETE) {
        if (status == ZCL_STA_SUCCESS) {
            ota_mcuReboot();
        } else {
            ota_queryStart(OTA_PERIODIC_QUERY_INTERVAL);
        }
    }
}

void hal_zigbee_init_ota() {
    // This registers OTA cluster in ZCL and does all SDK-internal setup
    ota_init(OTA_TYPE_CLIENT, telink_zigbee_hal_zcl_get_descriptors(),
             &ota_preamble, &ota_callback);
}

void hal_zigbee_set_image_type(uint16_t image_type) {
    ota_preamble.imageType = image_type;
}
