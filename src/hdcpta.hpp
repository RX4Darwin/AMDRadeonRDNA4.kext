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

// HDCP 2.x
constexpr uint32_t kH2Destroy = 9, kH2SetEncryption = 11, kH2Status = 12, kH2Create = 14, kH2Message = 15;
constexpr uint32_t kH2NegotiateMax = 3;   // TA_HDCP2_CONTENT_TYPE_NEGOTIATION_TYPE__MAX_SUPPORTED
// ta_hdcp2_msg_id; TA_HDCP_HDCP2_MSG_ID_MAX_SIZE__ of the sink's, each with its id byte
constexpr uint32_t H2Null = 1, H2AkeInit = 2, H2AkeSendCert = 3, H2AkeNoStoredKm = 4, H2AkeStoredKm = 5,
                   H2AkeSendHPrime = 7, H2AkeSendPairingInfo = 8, H2LcInit = 9, H2LcSendLPrime = 10, H2SkeSendEks = 11,
                   H2ContentStreamTypeDp = 129;
constexpr uint32_t kH2CertSize = 534, kH2HPrimeSize = 33, kH2PairingSize = 17, kH2LPrimeSize = 33;
// hdcp2_create_session_v2 input / output
constexpr uint32_t kH2InNegotiate = kIn + 4;
constexpr uint32_t kH2OutSession  = kOut;
// hdcp2_prepare_process_authentication_message_v2 input: process.msgN_desc (id, size), receiver_message, prepare.msgN_id
constexpr uint32_t kH2InDesc  = kIn + 4;     // three (id, size) pairs
constexpr uint32_t kH2InRx    = kIn + 28;
constexpr uint32_t kH2InPrep1 = kIn + 572, kH2InPrep2 = kIn + 576;
// ... output: process.is_km_stored, process.msg1_status, msg2_status; prepare.transmitter_message
constexpr uint32_t kH2OutKmStored = kOut + 8, kH2OutRepeater = kOut + 16;
constexpr uint32_t kH2OutMsg1     = kOut + 20, kH2OutMsg2 = kOut + 24;
constexpr uint32_t kH2OutTx       = kOut + 56;
// hdcp2_get_encryption_status output (hdcp2_type at kOut)
constexpr uint32_t kH2OutLevel = kOut + 4;

} // namespace HdcpTa

#endif /* HdcpTa_hpp */
