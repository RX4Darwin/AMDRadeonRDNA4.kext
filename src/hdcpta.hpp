//
//  hdcpta.hpp
//  AMDRadeonRDNA4
//
//  The HDCP and DTM trusted applications' shared buffers (amdgpu's
//  modules/hdcp/hdcp_psp.h): the byte offsets of the fields the kext uses,
//  the command ids and the status values. test/atomdump.cpp checks every
//  offset against Linux's own header. docs/hdcp-plan.md.
//

#ifndef HdcpTa_hpp
#define HdcpTa_hpp

#include <stdint.h>

namespace HdcpTa {

// ta_dtm_shared_memory
constexpr uint32_t kDtmCmd    = 0;
constexpr uint32_t kDtmStatus = 8;
constexpr uint32_t kDtmIn     = 16;   // ta_dtm_topology_update_input_v3, dwords in DtmV3 order
enum DtmV3 : uint32_t {
	DisplayHandle, IsActive, IsMiracast, Controller, DdcLine, LinkEnc, StreamEnc, MstVcid, IsAssr,
	MaxVersion, EncoderType, PhyId, LinkHdcpCap, DioOutputType, DioOutputId, DtmV3Count,
};
constexpr uint32_t kDtmTopologyV3    = 4;    // TA_DTM_COMMAND__TOPOLOGY_UPDATE_V3
constexpr uint32_t kDtmGenericFail   = 1;    // TA_DTM_STATUS__GENERIC_FAILURE: preset, so an answer is seen
constexpr uint32_t kMaxVersion23     = 23;   // TA_DTM_HDCP_VERSION_MAX_SUPPORTED__2_3
constexpr uint32_t kEncoderDig       = 16;   // TA_DTM_ENCODER_TYPE__DIG
constexpr uint32_t kDioDirect        = 1;    // TA_DTM_DIO_OUTPUT_TYPE__DIRECT
constexpr uint32_t kControllerD0     = 1;    // CONTROLLER_ID_D0: controller = this + OTG

// ta_hdcp_shared_memory
constexpr uint32_t kCmd    = 0;
constexpr uint32_t kStatus = 4;      // ta_hdcp_status, 0 = success
constexpr uint32_t kIn     = 12;     // in_msg: the session (or display) handle first
constexpr uint32_t kOut    = 5136;   // out_msg

// HDCP 1.4
constexpr uint32_t kH1Create  = 1, kH1Destroy = 2, kH1FirstPart = 3, kH1Enable = 5, kH1Status = 7;
// hdcp1_first_part_authentication input
constexpr uint32_t kH1InBksv  = kIn + 4;    // 5 bytes
constexpr uint32_t kH1InBcaps = kIn + 14;
constexpr uint32_t kH1InR0p   = kIn + 16;   // 16 bits
// hdcp1_create_session output
constexpr uint32_t kH1OutSession = kOut;
constexpr uint32_t kH1OutAn      = kOut + 4;    // 8 bytes
constexpr uint32_t kH1OutAksv    = kOut + 12;   // 5 bytes
constexpr uint32_t kH1OutAinfo   = kOut + 17;
// hdcp1_first_part_authentication output: authentication_status; get_encryption_status: protection_level
constexpr uint32_t kH1OutAuth    = kOut;
constexpr uint32_t kH1OutLevel   = kOut;
constexpr uint32_t kH1Authenticated = 4, kH1FirstPartComplete = 2, kH1Revoked = 10;

constexpr uint32_t kGetSrm = 19;   // TA_HDCP_COMMAND__HDCP_GET_SRM

} // namespace HdcpTa

#endif /* HdcpTa_hpp */
