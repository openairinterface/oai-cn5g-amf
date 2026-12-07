/*
 * SPDX-License-Identifier: LicenseRef-CSSL-1.0
 */

#include "amf_sbi.hpp"
#include "DlNasTransport.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <regex>
#include <cctype>

#include "3gpp_24.501.hpp"
#include "3gpp_29.500.h"
#include "3gpp_29.502.h"
#include "AmfEventReport.h"
#include "amf.hpp"
#include "amf_app.hpp"
#include "amf_config.hpp"
#include "amf_conversions.hpp"
#include "amf_n1.hpp"
#include "amf_sbi_helper.hpp"
#include "http_client.hpp"
#include "itti.hpp"
#include "itti_dispatch.hpp"
#include "itti_msg_amf_app.hpp"
#include "itti_msg_n2.hpp"
#include "mime_parser.hpp"
#include "nas_context.hpp"
#include "output_wrapper.hpp"
#include "ue_context.hpp"
#include "utils.hpp"
#include "Guami.h"
#include "SdmSubscription.h"
#include "string.hpp"

using namespace oai::config;
using namespace amf_application;
using namespace oai::amf::api;
extern itti_mw* itti_inst;
extern std::unique_ptr<oai::config::amf_config> amf_cfg;
extern amf_sbi* amf_sbi_inst;
extern amf_n1* amf_n1_inst;
extern amf_app* amf_app_inst;
extern std::shared_ptr<oai::http::http_client> http_client_inst;

namespace {
constexpr bool kSsrfStrictHostPolicy = false;

// RFC 3986 percent-encoding for a query-string VALUE. Unreserved
// characters pass through unchanged, everything else (incl. '{', '}', '"', ' ',
// ',', '&', '=') is percent-encoded. Decoding the result yields exactly the
// input, so valid values are unaffected.
std::string url_encode(const std::string& value) {
  // TODO: temporary disable this function
  return value;
  static const char hex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(value.size() * 3);
  for (unsigned char c : value) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
        c == '~') {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(hex[(c >> 4) & 0x0F]);
      out.push_back(hex[c & 0x0F]);
    }
  }
  return out;
}

std::string to_lower_copy(const std::string& s) {
  std::string r = s;
  std::transform(r.begin(), r.end(), r.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return r;
}

// Reject link-local and IPv6 link-local (fe80::/10)
bool is_link_local_or_metadata(const std::string& host_lower) {
  if (host_lower.rfind("169.254.", 0) == 0) return true;
  if (host_lower.rfind("fe80:", 0) == 0) return true;
  return false;
}

bool is_loopback_host(const std::string& host_lower) {
  return host_lower == "localhost" || host_lower == "::1" ||
         host_lower == "0.0.0.0" || host_lower.rfind("127.", 0) == 0;
}

// Backward-compatibility shim for legacy callback URIs that were registered
// without a scheme. Keep this normalization local to the event callback path
// so the shared outbound URI validator stays strict for other requests.
std::string normalize_http_callback_uri(const std::string& uri) {
  const auto scheme_end = uri.find("://");
  if (scheme_end == std::string::npos) {
    return "http://" + uri;
  }
  if (scheme_end == 0) {
    return "http" + uri;
  }
  return uri;
}

// When a request that a caller is waiting on (via promise_id) fails
// before/without a response being produced, resolve the promise with a failure
// so the caller returns immediately instead of blocking until the
// GATEWAY_TIMEOUT.
void resolve_promise_failure(uint32_t promise_id) {
  if (promise_id == 0 || amf_app_inst == nullptr) return;
  nlohmann::json response_data                = {};
  response_data[kSbiResponseHttpResponseCode] = 0;
  amf_app_inst->trigger_process_response(promise_id, response_data);
}
}  // namespace

//------------------------------------------------------------------------------
bool amf_sbi::is_allowed_uri(const std::string& uri) {
  // Scheme must be present and be http/https. https is preferred but http is
  // accepted so that non-TLS intra-core deployments keep working.
  std::string rest      = {};
  const auto scheme_end = uri.find("://");
  if (scheme_end == std::string::npos) {
    Logger::amf_sbi().warn(
        "Rejecting outbound URI (no scheme / not absolute): %s", uri.c_str());
    return false;
  } else if (scheme_end == 0) {
    Logger::amf_sbi().warn(
        "Rejecting outbound URI (empty scheme): %s", uri.c_str());
    return false;
  } else {
    const std::string scheme = to_lower_copy(uri.substr(0, scheme_end));
    if (scheme != "http" && scheme != "https") {
      Logger::amf_sbi().warn(
          "Rejecting outbound URI (unsupported scheme '%s'): %s",
          scheme.c_str(), uri.c_str());
      return false;
    }
    // Extract the authority (up to the first '/', '?' or '#').
    rest = uri.substr(scheme_end + 3);
  }

  const auto authority_end = rest.find_first_of("/?#");
  std::string authority    = (authority_end == std::string::npos) ?
                                 rest :
                                 rest.substr(0, authority_end);

  // Strip any userinfo ("user:pass@").
  const auto at = authority.rfind('@');
  if (at != std::string::npos) authority = authority.substr(at + 1);

  // Extract the host, handling "[ipv6]:port" and "host:port".
  std::string host;
  if (!authority.empty() && authority.front() == '[') {
    const auto close = authority.find(']');
    if (close == std::string::npos) {
      Logger::amf_sbi().warn(
          "Rejecting outbound URI (malformed IPv6 authority): %s", uri.c_str());
      return false;
    }
    host = authority.substr(1, close - 1);
  } else {
    host = authority.substr(0, authority.find(':'));
  }

  if (host.empty()) {
    Logger::amf_sbi().warn(
        "Rejecting outbound URI (empty host): %s", uri.c_str());
    return false;
  }

  const std::string host_lower = to_lower_copy(host);
  if (is_link_local_or_metadata(host_lower)) {
    Logger::amf_sbi().warn(
        "Rejecting outbound URI (link-local / metadata host '%s'): %s",
        host.c_str(), uri.c_str());
    return false;
  }

  if (kSsrfStrictHostPolicy && is_loopback_host(host_lower)) {
    Logger::amf_sbi().warn(
        "Rejecting outbound URI (loopback host '%s' blocked by strict SSRF "
        "policy): %s",
        host.c_str(), uri.c_str());
    return false;
  }

  return true;
}

//------------------------------------------------------------------------------
void amf_sbi_task(void*) {
  const task_id_t task_id = TASK_AMF_SBI;
  itti_inst->notify_task_ready(task_id);
  do {
    std::shared_ptr<itti_msg> shared_msg = itti_inst->receive_msg(task_id);
    auto* msg                            = shared_msg.get();
    switch (msg->msg_type) {
      case NSMF_PDU_SESSION_CREATE_SM_CTX: {
        Logger::amf_sbi().info("Running ITTI_SMF_PDU_SESSION_CREATE_SM_CTX");
        itti_dispatch<itti_nsmf_pdusession_create_sm_context>(
            msg, [&](auto& m) { amf_sbi_inst->handle_itti_message(m); });
      } break;

      case NSMF_PDU_SESSION_UPDATE_SM_CTX: {
        Logger::amf_sbi().info(
            "Receive Nsmf_PDUSessionUpdateSMContext, handling ...");
        itti_dispatch<itti_nsmf_pdusession_update_sm_context>(
            msg, [&](auto& m) { amf_sbi_inst->handle_itti_message(m); });
      } break;

      case NSMF_PDU_SESSION_RELEASE_SM_CTX: {
        Logger::amf_sbi().info(
            "Receive Nsmf_PDUSessionReleaseSMContext, handling ...");
        itti_dispatch<itti_nsmf_pdusession_release_sm_context>(
            msg, [&](auto& m) { amf_sbi_inst->handle_itti_message(m); });
      } break;

      case PDU_SESSION_RESOURCE_SETUP_RESPONSE: {
        Logger::amf_sbi().info(
            "Receive PDU Session Resource Setup response, handling ...");
        itti_dispatch<itti_pdu_session_resource_setup_response>(
            msg, [&](auto& m) { amf_sbi_inst->handle_itti_message(m); });
      } break;

      case SBI_REGISTER_NF_INSTANCE_REQUEST: {
        Logger::amf_sbi().info(
            "Receive Register NF Instance Request, handling ...");
        itti_dispatch<itti_sbi_register_nf_instance_request>(
            msg, [&](auto& m) { amf_sbi_inst->handle_itti_message(m); });
      } break;

      case SBI_UPDATE_NF_INSTANCE_REQUEST: {
        Logger::amf_sbi().info(
            "Receive Update NF Instance Request, handling ...");
        itti_dispatch<itti_sbi_update_nf_instance_request>(
            msg, [&](auto& m) { amf_sbi_inst->handle_itti_message(m); });
      } break;

      case SBI_DEREGISTER_NF_INSTANCE_REQUEST: {
        Logger::amf_sbi().info(
            "Receive Deregister NF Instance Request, handling ...");
        itti_dispatch<itti_sbi_deregister_nf_instance_request>(
            msg, [&](auto& m) { amf_sbi_inst->handle_itti_message(m); });
      } break;

      case SBI_NOTIFY_SUBSCRIBED_EVENT: {
        Logger::amf_sbi().info(
            "Receive Notify Subscribed Event Request, handling ...");
        itti_dispatch<itti_sbi_notify_subscribed_event>(
            msg, [&](auto& m) { amf_sbi_inst->handle_itti_message(m); });
      } break;

      case SBI_SLICE_SELECTION_SUBSCRIPTION_DATA: {
        Logger::amf_sbi().info(
            "Receive Slice Selection Subscription Data Retrieval Request, "
            "handling ...");
        itti_dispatch<itti_sbi_slice_selection_subscription_data>(
            msg, [&](auto& m) { amf_sbi_inst->handle_itti_message(m); });
      } break;

      case SBI_NETWORK_SLICE_SELECTION_INFORMATION: {
        Logger::amf_sbi().info(
            "Receive Network Slice Selection Information Request, "
            "handling ...");
        itti_dispatch<itti_sbi_network_slice_selection_information>(
            msg, [&](auto& m) { amf_sbi_inst->handle_itti_message(m); });
      } break;

      case SBI_NETWORK_SLICE_SELECTION_DISCOVERY: {
        Logger::amf_sbi().info(
            "Receive Network Slice Selection Discovery, "
            "handling ...");
        itti_dispatch<itti_sbi_network_slice_selection_discovery>(
            msg, [&](auto& m) { amf_sbi_inst->handle_itti_message(m); });
      } break;

      case SBI_N1_MESSAGE_NOTIFY: {
        Logger::amf_sbi().info(
            "Receive N1 Message Notify message, "
            "handling ...");
        itti_dispatch<itti_sbi_n1_message_notify>(
            msg, [&](auto& m) { amf_sbi_inst->handle_itti_message(m); });
      } break;

      case SBI_N2_INFO_NOTIFY: {
        Logger::amf_sbi().info(
            "Receive N2 Info Notify message, "
            "handling ...");
        itti_dispatch<itti_sbi_n2_info_notify>(
            msg, [&](auto& m) { amf_sbi_inst->handle_itti_message(m); });
      } break;

      case SBI_NF_INSTANCE_DISCOVERY: {
        Logger::amf_sbi().info(
            "Receive N1 NF Instance Discovery message, "
            "handling ...");
        itti_dispatch<itti_sbi_nf_instance_discovery>(
            msg, [&](auto& m) { amf_sbi_inst->handle_itti_message(m); });
      } break;

      case SBI_DETERMINE_LOCATION_REQUEST: {
        Logger::amf_sbi().info(
            "Receive Determine Location Request message, "
            "handling ...");
        itti_dispatch<itti_sbi_determine_location_request>(
            msg, [&](auto& m) { amf_sbi_inst->handle_itti_message(m); });
      } break;

      case SBI_UE_AUTHENTICATION_REQUEST: {
        Logger::amf_sbi().info(
            "Receive UE Authentication Request message, "
            "handling ...");
        itti_dispatch<itti_sbi_ue_authentication_request>(
            msg, [&](auto& m) { amf_sbi_inst->handle_itti_message(m); });
      } break;

      case SBI_UE_AUTHENTICATION_CONFIRMATION: {
        Logger::amf_sbi().info(
            "Receive UE Authentication Confirmation message, "
            "handling ...");
        itti_dispatch<itti_sbi_ue_authentication_confirmation>(
            msg, [&](auto& m) { amf_sbi_inst->handle_itti_message(m); });
      } break;

      case SBI_REGISTER_WITH_UDM: {
        Logger::amf_sbi().info(
            "Receive AMF Registration for 3GPP Access message, "
            "handling ...");
        itti_dispatch<itti_sbi_register_with_udm>(
            msg, [&](auto& m) { amf_sbi_inst->handle_itti_message(m); });
      } break;

      case SBI_RETRIEVE_AM_DATA: {
        Logger::amf_sbi().info(
            "Receive Access and Mobility Subscription Data Retrieval message, "
            "handling ...");
        itti_dispatch<itti_sbi_retrieve_am_data>(
            msg, [&](auto& m) { amf_sbi_inst->handle_itti_message(m); });
      } break;

      case SBI_RETRIEVE_SMF_SELECTION_SUBSCRIPTION_DATA: {
        Logger::amf_sbi().info(
            "Receive SMF Selection Subscription Data Retrieval message, "
            "handling ...");
        itti_dispatch<itti_sbi_retrieve_smf_selection_subscription_data>(
            msg, [&](auto& m) { amf_sbi_inst->handle_itti_message(m); });
      } break;

      case SBI_PCF_DISCOVERY: {
        Logger::amf_sbi().info(
            "Receive PCF Discovery message, "
            "handling ...");
        itti_dispatch<itti_sbi_pcf_discovery>(
            msg, [&](auto& m) { amf_sbi_inst->handle_itti_message(m); });
      } break;

      case SBI_AM_POLICY_ASSOCIATION: {
        Logger::amf_sbi().info(
            "Receive AM Policy Association message, "
            "handling ...");
        itti_dispatch<itti_sbi_am_policy_association>(
            msg, [&](auto& m) { amf_sbi_inst->handle_itti_message(m); });
      } break;

      case SBI_AM_POLICY_ASSOCIATION_TERMINATION: {
        Logger::amf_sbi().info(
            "Receive AM Policy Association Termination message, "
            "handling ...");
        itti_dispatch<itti_sbi_am_policy_association_termination>(
            msg, [&](auto& m) { amf_sbi_inst->handle_itti_message(m); });
      } break;

      case SBI_AM_POLICY_ASSOCIATION_UPDATE: {
        Logger::amf_sbi().info(
            "Receive AM Policy Association Update message, "
            "handling ...");
        itti_dispatch<itti_sbi_am_policy_association_update>(
            msg, [&](auto& m) { amf_sbi_inst->handle_itti_message(m); });
      } break;

      case SBI_AM_POLICY_ASSOCIATION_RETRIEVAL: {
        Logger::amf_sbi().info(
            "Receive AM Policy Association Retrieval message, "
            "handling ...");
        itti_dispatch<itti_sbi_am_policy_association_retrieval>(
            msg, [&](auto& m) { amf_sbi_inst->handle_itti_message(m); });
      } break;

      case SBI_UE_CONTEXT_IN_SMF_DATA_RETRIEVAL: {
        Logger::amf_sbi().info(
            "Receive UE Context In SMF Data Retrieval message, "
            "handling ...");
        itti_dispatch<itti_sbi_ue_context_in_smf_data_retrieval>(
            msg, [&](auto& m) { amf_sbi_inst->handle_itti_message(m); });
      } break;

      case SBI_SDM_SUBSCRIBE: {
        Logger::amf_sbi().info("Receive SDM Subscribe message, handling ...");
        itti_sbi_sdm_subscribe* m = dynamic_cast<itti_sbi_sdm_subscribe*>(msg);
        if (!m) break;
        amf_sbi_inst->handle_itti_message(std::ref(*m));
      } break;

      case SBI_SDM_UNSUBSCRIBE: {
        Logger::amf_sbi().info("Receive SDM Unsubscribe message, handling ...");
        itti_sbi_sdm_unsubscribe* m =
            dynamic_cast<itti_sbi_sdm_unsubscribe*>(msg);
        if (!m) break;
        amf_sbi_inst->handle_itti_message(std::ref(*m));
      } break;

      case TERMINATE: {
        if (itti_msg_terminate* terminate =
                dynamic_cast<itti_msg_terminate*>(msg)) {
          Logger::amf_sbi().info("Received terminate message");
          return;
        }
      } break;
      default: {
        Logger::amf_sbi().info(
            "Receive unknown message type %d", msg->msg_type);
      }
    }
  } while (true);
}

//------------------------------------------------------------------------------
amf_sbi::amf_sbi() {
  if (itti_inst->create_task(TASK_AMF_SBI, amf_sbi_task, nullptr)) {
    Logger::amf_sbi().error("Cannot create task TASK_AMF_SBI");
    throw std::runtime_error("Cannot create task TASK_AMF_SBI");
  }
  Logger::amf_sbi().startup("amf_sbi started");
}

//------------------------------------------------------------------------------
amf_sbi::~amf_sbi() {}

//------------------------------------------------------------------------------
void amf_sbi::handle_itti_message(
    itti_pdu_session_resource_setup_response& itti_msg) {
  // TODO:
}

//------------------------------------------------------------------------------
void amf_sbi::handle_itti_message(
    itti_nsmf_pdusession_update_sm_context& itti_msg) {
  std::shared_ptr<ue_context> uc =
      amf_app_inst->get_ue_context(itti_msg.amf_ue_ngap_id);
  if (uc == nullptr) {
    resolve_promise_failure(itti_msg.promise_id);
    return;
  }

  std::string supi = uc->supi;

  Logger::amf_sbi().debug(
      "Send PDU Session Update SM Context Request to SMF (SUPI %s, PDU Session "
      "ID %d)",
      supi.c_str(), itti_msg.pdu_session_id);

  std::shared_ptr<pdu_session_context> psc = {};
  if (!uc->get_pdu_session_context(itti_msg.pdu_session_id, psc)) {
    resolve_promise_failure(itti_msg.promise_id);
    return;
  }

  std::string remote_uri = {};
  if (!amf_sbi_helper::get_smf_pdu_session_context_uri(psc, remote_uri)) {
    Logger::amf_sbi().error("Could not find Nsmf_PDUSession URI");
    resolve_promise_failure(itti_msg.promise_id);
    return;
  }
  remote_uri += NSMF_PDU_SESSION_MODIFY;

  Logger::amf_sbi().debug("SMF URI: %s", remote_uri.c_str());

  std::string n1sm_msg                      = {};
  std::string n2sm_msg                      = {};
  nlohmann::json pdu_session_update_request = {};

  if (itti_msg.is_n1sm_set) {
    pdu_session_update_request[oai::utils::N1_SM_CONTENT_ID]["contentId"] =
        oai::utils::N1_SM_CONTENT_ID;
    amf_conv::octet_stream_2_hex_stream(
        (uint8_t*) bdata(itti_msg.n1sm), blength(itti_msg.n1sm), n1sm_msg);
  }

  if (itti_msg.is_n2sm_set) {
    pdu_session_update_request["n2SmInfoType"] = itti_msg.n2sm_info_type;
    pdu_session_update_request["n2SmInfo"]["contentId"] =
        oai::utils::N2_SM_CONTENT_ID;
    amf_conv::octet_stream_2_hex_stream(
        (uint8_t*) bdata(itti_msg.n2sm), blength(itti_msg.n2sm), n2sm_msg);
  }

  // For N2 HO
  if (boost::iequals(itti_msg.ho_state, "PREPARING")) {
    pdu_session_update_request["hoState"] = "PREPARING";
  } else if (boost::iequals(itti_msg.ho_state, "PREPARED")) {
    pdu_session_update_request["hoState"] = "PREPARED";
  } else if (boost::iequals(itti_msg.ho_state, "COMPLETED")) {
    pdu_session_update_request["hoState"] = "COMPLETED";
  }

  // For Deactivation of User Plane connectivity
  if (boost::iequals(itti_msg.up_cnx_state, "DEACTIVATED")) {
    pdu_session_update_request["upCnxState"] = "DEACTIVATED";
  }

  // For Service Request
  if (boost::iequals(itti_msg.up_cnx_state, "ACTIVATING")) {
    pdu_session_update_request["upCnxState"] = "ACTIVATING";
  }

  std::string json_part = pdu_session_update_request.dump();

  bool request_result = send_http_request(
      remote_uri, json_part, n1sm_msg, n2sm_msg, supi, itti_msg.pdu_session_id,
      amf_cfg->support_features.http_version, itti_msg.promise_id);

  // On failure send_http_request() never resolves the promise (it only
  // resolves on the success path); resolve it here so a waiting caller does not
  // block until GATEWAY_TIMEOUT.
  if (!request_result) resolve_promise_failure(itti_msg.promise_id);

  if (request_result and
      (boost::iequals(itti_msg.n2sm_info_type, "PDU_RES_SETUP_RSP"))) {
    psc->up_cnx_state = up_cnx_state_e::UPCNX_STATE_ACTIVATED;
  }

  if (request_result and
      (boost::iequals(itti_msg.n2sm_info_type, "PDU_RES_SETUP_FAIL"))) {
    psc->up_cnx_state = up_cnx_state_e::UPCNX_STATE_DEACTIVATED;
  }
}

//------------------------------------------------------------------------------
void amf_sbi::handle_itti_message(itti_nsmf_pdusession_create_sm_context& smf) {
  Logger::amf_sbi().debug("Handle ITTI SMF_PDU_SESSION_CREATE_SM_CTX");

  std::shared_ptr<nas_context> nc = {};
  if (!amf_n1_inst->get_nas_ctx_by_amf_ue_id(smf.amf_ue_ngap_id, nc)) return;

  std::shared_ptr<ue_context> uc =
      amf_app_inst->get_ue_context(nc->amf_ue_ngap_id);
  if (uc == nullptr) return;

  // Create PDU Session Context if not available
  std::shared_ptr<pdu_session_context> psc = {};
  if (!uc->get_pdu_session_context(smf.pdu_sess_id, psc)) {
    try {
      psc = std::shared_ptr<pdu_session_context>(new pdu_session_context());
      uc->add_pdu_session_context(smf.pdu_sess_id, psc);
      psc->up_cnx_state = up_cnx_state_e::UPCNX_STATE_DEACTIVATED;
      Logger::amf_sbi().debug("Created a PDU Session Context");
    } catch (const std::exception& e) {
      Logger::amf_sbi().error(
          "Failed to create PDU Session Context for PDU Session ID %d: %s",
          smf.pdu_sess_id, e.what());
      return;
    }
  }

  if (!psc) {
    Logger::amf_sbi().error("No PDU Session Context available");
    return;
  }

  // Store corresponding info in PDU Session Context
  psc->amf_ue_ngap_id = nc->amf_ue_ngap_id;
  psc->ran_ue_ngap_id = nc->ran_ue_ngap_id;
  psc->req_type       = smf.req_type;
  psc->pdu_session_id = smf.pdu_sess_id;
  psc->snssai.sst     = smf.snssai.sst;
  psc->snssai.sd      = smf.snssai.sd;
  psc->plmn.mcc       = smf.plmn.mcc;
  psc->plmn.mnc       = smf.plmn.mnc;

  Logger::amf_sbi().debug(
      "PDU Session Context, NSSAI SST (0x%x) SD %s", psc->snssai.sst,
      psc->snssai.sd.c_str());

  // parse binary dnn and store
  std::string dnn =
      amf_cfg->default_dnn;  // If DNN doesn't available, use the default value
  if ((smf.dnn != nullptr) && (blength(smf.dnn) > 0)) {
    oai::utils::output_wrapper::print_buffer(
        "amf_sbi", "DNN Bit String", (uint8_t*) bdata(smf.dnn),
        blength(smf.dnn));

    char* tmp = amf_conv::bstring2charString(smf.dnn);
    dnn       = tmp;
    oai::utils::utils::free_wrapper((void**) &tmp);
  }

  // Convert dnn format to plain text string
  std::string nd_dnn = {};
  if (oai::utils::dotted_to_string(dnn, nd_dnn)) dnn = nd_dnn;

  Logger::amf_sbi().debug("Requested DNN: %s", dnn.c_str());
  psc->dnn = dnn;
  const bool roaming =
      nc->home_mcc != nc->serving_mcc || nc->home_mnc != nc->serving_mnc;
  psc->h_smf_uri.clear();
  // 3GPP TS 23.501 clause 6.3.2 / 3GPP TS 23.502 clause 4.3.2.2.2: without
  // LBO permission in the home subscription (lboRoamingAllowed in DnnInfo,
  // 3GPP TS 29.503 clause 6.1.6.2.6), the PDU session is home-routed. A V-SMF
  // in this PLMN controls the V-UPF and the H-SMF, discovered through the NRFs
  // and SEPPs, anchors the session in the home PLMN.
  const bool lbo_denied =
      roaming && !lbo_allowed(nc->supi, psc->snssai, psc->plmn, dnn);
  bool home_routed = false;
  if (lbo_denied) {
    auto endpoint = amf_cfg->smf_addr;
    std::vector<std::string> aliases;
    if (discover_home_nf(
            "SMF", "nsmf-pdusession", nc->home_mcc, nc->home_mnc,
            nc->serving_mcc, nc->serving_mnc, endpoint, aliases)) {
      home_routed    = true;
      psc->h_smf_uri = endpoint.uri_root + "/nsmf-pdusession/" +
                       (endpoint.api_version.empty() ?
                            oai::common::sbi::kDefaultSbiApiVersion :
                            endpoint.api_version);
      Logger::amf_sbi().info(
          "LBO not authorized by home subscription for DNN %s: home-routed "
          "PDU session, H-SMF %s",
          dnn.c_str(), psc->h_smf_uri.c_str());
    }
  }
  if (lbo_denied && !home_routed) {
    Logger::amf_sbi().warn(
        "LBO not authorized by home subscription for DNN %s and no H-SMF "
        "available",
        dnn.c_str());
    oai::nas::DlNasTransport dl;
    dl.SetPayloadContainerType(kN1SmInformation);
    dl.SetPayloadContainer(
        reinterpret_cast<uint8_t*>(bdata(smf.sm_msg)), blength(smf.sm_msg));
    dl.SetPduSessionId(smf.pdu_sess_id);
    dl.Set5gmmCause(
        static_cast<uint8_t>(_5gmmCauseEnum::kPayloadWasNotForwarded));
    std::vector<uint8_t> encoded(dl.GetLength());
    const auto size = dl.Encode(encoded.data(), encoded.size());
    if (size > 0) {
      auto msg = std::make_shared<itti_downlink_nas_transfer>(
          TASK_AMF_SBI, TASK_AMF_N1);
      msg->amf_ue_ngap_id = nc->amf_ue_ngap_id;
      msg->ran_ue_ngap_id = nc->ran_ue_ngap_id;
      msg->dl_nas         = blk2bstr(encoded.data(), size);
      msg->is_n2sm_set    = false;
      itti_inst->send_msg(msg);
    }
    return;
  }

  std::string smf_uri_root    = {};
  std::string smf_api_version = oai::common::sbi::kDefaultSbiApiVersion;
  if (!psc->smf_info.info_available) {
    if (roaming || (!amf_cfg->support_features.enable_simple_scenario &&
                    amf_cfg->support_features.enable_nf_registration)) {
      // Find NRF's URI
      std::string nrf_uri = {};
      if (!amf_sbi::get_nrf_uri(psc->snssai, psc->plmn, psc->dnn, nrf_uri)) {
        Logger::amf_sbi().error("No NRF available");
        // The SMF never learned about this session, drop the context
        uc->remove_pdu_sessions_context(smf.pdu_sess_id);
        return;
      }
      // Store NRF's URI in UE Context
      uc->nrf_uri = std::make_optional<std::string>(nrf_uri);
      Logger::amf_sbi().debug(
          "NRF NF Discover URI: %s",
          nrf_uri.c_str());  // use NRF to find suitable SMF based on snssai,
                             // plmn and dnn
      if (!discover_smf(
              smf_uri_root, smf_api_version, psc->snssai, psc->plmn, psc->dnn,
              nrf_uri)) {
        Logger::amf_sbi().error("SMF Selection, no SMF candidate is available");
        // The SMF never learned about this session, drop the context
        uc->remove_pdu_sessions_context(smf.pdu_sess_id);
        return;
      }

    } else if (!smf_selection_from_configuration(
                   smf_uri_root, smf_api_version)) {
      Logger::amf_sbi().error(
          "No SMF candidate is available (from configuration file)");
      // The SMF never learned about this session, drop the context
      uc->remove_pdu_sessions_context(smf.pdu_sess_id);
      return;
    }

    // Store SMF's info to be used with this PDU session
    psc->smf_info.info_available = true;
    psc->smf_info.uri_root       = smf_uri_root;
    psc->smf_info.api_version    = smf_api_version;
  } else {
    smf_uri_root    = psc->smf_info.uri_root;
    smf_api_version = psc->smf_info.api_version;
  }

  switch (smf.req_type & 0x07) {
    case kPduSessionInitialRequest: {
      // Check PTI
      if (blength(smf.sm_msg) < 3) {
        Logger::amf_sbi().error(
            "PDUSessionEstablishmentRequest message is too short");
        return;
      }
      uint8_t pti = ((uint8_t*) bdata(smf.sm_msg))[2];
      Logger::amf_sbi().debug(
          "Decoded PTI for PDUSessionEstablishmentRequest(0x%x)", pti);
      psc->is_n2sm_available = false;
      handle_pdu_session_initial_request(
          nc->supi, psc, smf_uri_root, smf_api_version, smf.sm_msg, dnn, uc);
    } break;
    case kExistingPduSession: {
      // TODO: PDU session re-establishment is not handled, the request is
      // silently dropped (TS 23.502 §4.3.3.2).
    } break;
    case kPduSessionTypeModificationRequest: {
      // TODO: unreachable — ul_nas_transport_handle only builds a create
      // request for the initial/existing types; a modification request is sent
      // to the SMF as UpdateSMContext instead. Wire up or remove.
    } break;
    default: {
      // TODO: should be removed
      // send Nsmf_PDUSession_UpdateSM_Context to SMF e.g., for PDU Session
      // release request
      send_pdu_session_update_sm_context_request(
          nc->supi, psc, smf.sm_msg, dnn);
    }
  }
}

//------------------------------------------------------------------------------
void amf_sbi::send_pdu_session_update_sm_context_request(
    const std::string& supi, std::shared_ptr<pdu_session_context>& psc,
    bstring sm_msg, const std::string& dnn) {
  Logger::amf_sbi().debug(
      "Send PDU Session Update SM Context Request to SMF (SUPI %s, PDU Session "
      "ID %d, %s)",
      supi.c_str(), psc->pdu_session_id, psc->smf_info.addr.c_str());

  std::string remote_uri = {};
  if (!amf_sbi_helper::get_smf_pdu_session_context_uri(psc, remote_uri)) {
    Logger::amf_sbi().error("Could not find Nsmf_PDUSession URI");
    return;
  }
  remote_uri += NSMF_PDU_SESSION_MODIFY;

  Logger::amf_sbi().debug("SMF URI: %s", remote_uri.c_str());

  nlohmann::json pdu_session_update_request = {};
  pdu_session_update_request[oai::utils::N1_SM_CONTENT_ID]["contentId"] =
      oai::utils::N1_SM_CONTENT_ID;
  std::string json_part = pdu_session_update_request.dump();

  std::string n1sm_msg = {};
  amf_conv::octet_stream_2_hex_stream(
      (uint8_t*) bdata(sm_msg), blength(sm_msg), n1sm_msg);

  send_http_request(
      remote_uri, json_part, n1sm_msg, "", supi, psc->pdu_session_id,
      amf_cfg->support_features.http_version);
}

//------------------------------------------------------------------------------
void amf_sbi::handle_pdu_session_initial_request(
    const std::string& supi, std::shared_ptr<pdu_session_context>& psc,
    const std::string& smf_uri_root, const std::string& smf_api_version,
    bstring sm_msg, const std::string& dnn,
    const std::shared_ptr<ue_context>& uc) {
  Logger::amf_sbi().debug(
      "Handle PDU Session Establishment Request (SUPI %s, PDU Session ID %d)",
      supi.c_str(), psc->pdu_session_id);

  std::string remote_uri = amf_sbi_helper::get_smf_pdu_session_base_uri(
      smf_uri_root, smf_api_version);

  Logger::amf_sbi().debug("SMF's URI: %s", remote_uri.c_str());

  nlohmann::json session_estb_request   = {};
  session_estb_request["supi"]          = supi;
  session_estb_request["dnn"]           = dnn;
  session_estb_request["sNssai"]["sst"] = psc->snssai.sst;
  session_estb_request["sNssai"]["sd"]  = psc->snssai.sd;
  session_estb_request["pduSessionId"]  = psc->pdu_session_id;
  // TODO: derive requestType from the SM NAS message (TS 29.502 §5.6.2.2).
  session_estb_request["requestType"] = "INITIAL_REQUEST";  // TODO: from SM_MSG
  session_estb_request["servingNfId"] = amf_app_inst->get_nf_instance();
  session_estb_request["servingNetwork"]["mcc"] = psc->plmn.mcc;
  session_estb_request["servingNetwork"]["mnc"] = psc->plmn.mnc;
  // TODO: derive anType from the UE access type (TS 23.501 §5.6.1).
  session_estb_request["anType"]             = "3GPP_ACCESS";  // TODO
  session_estb_request["ratType"]            = "NR";
  session_estb_request["selMode"]            = "VERIFIED";
  session_estb_request["epsInterworkingInd"] = "NONE";

  if (!psc->h_smf_uri.empty()) {
    // Home-routed PDU session: the V-SMF contacts the H-SMF over N16 (3GPP
    // TS 23.502 clause 4.3.2.2.2)
    session_estb_request["hSmfUri"] = psc->h_smf_uri;
  }

  session_estb_request["smContextStatusUri"] =
      amf_sbi_helper::get_sm_context_status_notification_uri(
          amf_cfg->sbi, supi, psc->pdu_session_id);
  session_estb_request["n1SmMsg"]["contentId"] = oai::utils::N1_SM_CONTENT_ID;

  // GUAMI
  oai::_3gpp::model::Guami guami           = {};
  oai::_3gpp::model::PlmnIdNid plmn_id_nid = {};
  std::string amf_id                       = {};
  amf_conv::get_amf_id(
      amf_cfg->guami.region_id, amf_cfg->guami.amf_set_id,
      amf_cfg->guami.amf_pointer, amf_id);
  guami.setAmfId(amf_id);
  plmn_id_nid.setMcc(psc->plmn.mcc);
  plmn_id_nid.setMnc(psc->plmn.mnc);
  guami.setPlmnId(plmn_id_nid);
  nlohmann::json guami_json = {};
  to_json(guami_json, guami);
  session_estb_request["guami"] = guami_json;

  // UE location
  oai::_3gpp::model::UserLocation user_location = {};
  oai::_3gpp::model::NrLocation nr_location     = {};
  oai::_3gpp::model::Tai tai                    = {};
  oai::_3gpp::model::PlmnId plmn_id             = {};
  plmn_id.setMcc(psc->plmn.mcc);
  plmn_id.setMnc(psc->plmn.mnc);
  tai.setPlmnId(plmn_id);
  tai.setTac(std::to_string(uc->tai.tac));
  oai::_3gpp::model::GNbId gnb_id = {};
  gnb_id.setBitLength(32);
  gnb_id.setGNBValue(std::to_string(uc->gnb_id));
  oai::_3gpp::model::GlobalRanNodeId global_ran_node_id = {};
  global_ran_node_id.setGNbId(gnb_id);
  global_ran_node_id.setPlmnId(plmn_id);
  oai::_3gpp::model::Ncgi ncgi = {};
  // ncgi.setNid(""); //TODO:
  std::string nr_cell_id_str = {};
  amf_conv::int_to_string_hex(uc->cgi.nrCellId, nr_cell_id_str, 9);
  ncgi.setNrCellId(nr_cell_id_str);
  ncgi.setPlmnId(plmn_id);
  nr_location.setTai(tai);
  // TODO: nr_location.setGlobalGnbId(global_ran_node_id);
  nr_location.setNcgi(ncgi);
  user_location.setNrLocation(nr_location);
  nlohmann::json user_location_json = {};
  to_json(user_location_json, user_location);
  session_estb_request["ueLocation"] = user_location_json;

  std::string json_part = session_estb_request.dump();
  Logger::amf_sbi().debug("Message body %s", json_part.c_str());

  std::string n1sm_msg = {};
  amf_conv::octet_stream_2_hex_stream(
      (uint8_t*) bdata(sm_msg), blength(sm_msg), n1sm_msg);

  send_http_request(
      remote_uri, json_part, n1sm_msg, "", supi, psc->pdu_session_id,
      amf_cfg->support_features.http_version);
}

//------------------------------------------------------------------------------
void amf_sbi::handle_itti_message(
    itti_nsmf_pdusession_release_sm_context& itti_msg) {
  std::shared_ptr<pdu_session_context> psc = itti_msg.psc;
  if (!psc) {
    Logger::amf_sbi().error(
        "Could not find PDU Session Context (SUPI %s, PDU Session ID %d), "
        "cannot send Nsmf_PDUSession_ReleaseSMContext to SMF",
        itti_msg.supi.c_str(), itti_msg.pdu_session_id);
    return;
  }

  std::string remote_uri = {};
  if (!amf_sbi_helper::get_smf_pdu_session_context_uri(psc, remote_uri)) {
    Logger::amf_sbi().error("Could not find Nsmf_PDUSession URI");
    return;
  }
  remote_uri += NSMF_PDU_SESSION_RELEASE;
  Logger::amf_sbi().debug("SMF's URI: %s", remote_uri.c_str());

  nlohmann::json pdu_session_release_request;
  // TODO: cause, 5gMmCauseValue, userLocation and n2SmInfo are all
  // unpopulated (TS 29.502 §5.6.2.3).
  pdu_session_release_request["cause"] = "REL_DUE_TO_REACTIVATION";  // TODO:
  // pdu_session_release_request["ngApCause"] = "radioNetwork";
  // TODO: 5gMmCauseValue
  // TODO: UserLocation
  // TODO: N2SmInfo
  std::string msg_body = pdu_session_release_request.dump();

  nlohmann::json response_json = {};
  uint32_t response_code       = 0;

  send_http_request(
      remote_uri, oai::common::sbi::method_e::POST, msg_body, response_json,
      response_code, amf_cfg->support_features.http_version);

  nlohmann::json response_data                = {};
  response_data[kSbiResponseHttpResponseCode] = response_code;
  response_data[kSbiResponseJsonData]         = response_json;

  // Notify to the result
  if (itti_msg.promise_id > 0) {
    amf_app_inst->trigger_process_response(itti_msg.promise_id, response_data);
    return;
  }
}

//------------------------------------------------------------------------------
void amf_sbi::handle_itti_message(itti_sbi_notify_subscribed_event& itti_msg) {
  Logger::amf_sbi().debug("Send notification for the subscribed events");

  for (auto i : itti_msg.event_notifs) {
    // Fill the json part
    nlohmann::json json_data         = {};
    json_data["notifyCorrelationId"] = i.get_notify_correlation_id();
    auto report_lists                = nlohmann::json::array();
    nlohmann::json report            = {};

    std::vector<oai::_3gpp::model::AmfEventReport> event_reports = {};
    i.get_reports(event_reports);
    for (auto r : event_reports) {
      auto report_type                = r.getType().getValue();
      nlohmann::json report_type_json = {};
      to_json(report_type_json, report_type);
      report["type"]            = report_type_json;
      report["state"]["active"] = true;
      if (r.supiIsSet()) {
        report["supi"] = r.getSupi();
      }
      if (r.locationIsSet()) {
        report["location"] =
            r.getLocation();  // get eutraLocation, nrLocation, n3gaLocation?
      }
      if (r.rmInfoListIsSet()) {
        report["rmInfoList"] = r.getRmInfoList();
      }
      if (r.cmInfoListIsSet()) {
        report["cmInfoList"] = r.getCmInfoList();
      }
      if (r.reachabilityIsSet()) {
        auto report_reachability = r.getReachability().getValue();
        nlohmann::json report_reachability_json = {};
        to_json(report_reachability_json, report_reachability);
        report["reachability"] = report_reachability_json;
      }
      if (r.lossOfConnectReasonIsSet()) {
        auto report_loss_of_connect_reason =
            r.getLossOfConnectReason().getValue();
        nlohmann::json report_loss_of_connect_reason_json = {};
        to_json(
            report_loss_of_connect_reason_json, report_loss_of_connect_reason);
        report["lossOfConnectReason"] = report_loss_of_connect_reason_json;
      }

      if (r.ranUeNgapIdIsSet()) {
        report["ranUeNgapId"] = r.getRanUeNgapId();
      }
      if (r.amfUeNgapIdIsSet()) {
        report["amfUeNgapId"] = r.getAmfUeNgapId();
      }
      if (r.commFailureIsSet()) {
        report["commFailure"] = r.getCommFailure();
      }

      // Timestamp
      std::time_t time_epoch_ntp = std::time(nullptr);
      uint64_t tv_ntp =
          time_epoch_ntp;            // not needed: + SECONDS_SINCE_FIRST_EPOCH;
      report["timeStamp"] = tv_ntp;  // don't convert to string, leave as int64
      report_lists.push_back(report);
    }

    json_data["reportList"] = report_lists;

    std::string body             = json_data.dump();
    nlohmann::json response_json = {};

    std::string uri         = i.get_notify_uri();
    std::string request_uri = normalize_http_callback_uri(uri);
    uint32_t response_code  = 0;

    // Validate the URL before using it
    if (request_uri != uri) {
      Logger::amf_sbi().warn(
          "Normalizing legacy callback notifyUri '%s' to '%s'", uri.c_str(),
          request_uri.c_str());
    }

    if (!is_allowed_uri(request_uri)) {
      Logger::amf_sbi().warn(
          "Skipping event notification: notifyUri rejected by SSRF policy");
      continue;
    }

    send_http_request(
        request_uri, oai::common::sbi::method_e::POST, body, response_json,
        response_code, amf_cfg->support_features.http_version);
    // TODO: process the response
  }
  return;
}

//------------------------------------------------------------------------------
void amf_sbi::handle_itti_message(
    itti_sbi_slice_selection_subscription_data& itti_msg) {
  auto endpoint      = amf_cfg->udm_addr;
  const bool roaming = itti_msg.home_mcc != itti_msg.plmn.mcc ||
                       itti_msg.home_mnc != itti_msg.plmn.mnc;
  std::vector<std::string> aliases;
  nlohmann::json response_data = {};
  uint32_t response_code       = 503;
  const bool selected =
      !roaming || discover_home_nf(
                      "UDM", "nudm-sdm", itti_msg.home_mcc, itti_msg.home_mnc,
                      itti_msg.plmn.mcc, itti_msg.plmn.mnc, endpoint, aliases);
  if (selected) {
    // 3GPP TS 29.503 clause 6.1.3.2 (Nssai resource): the destination is the
    // subscriber's H-UDM, while plmn-id identifies the serving network whose
    // subscription data is requested.
    auto uri =
        amf_sbi_helper::get_udm_slice_selection_subscription_data_retrieval_uri(
            endpoint, itti_msg.supi);
    nlohmann::json serving = {
        {"mcc", itti_msg.plmn.mcc}, {"mnc", itti_msg.plmn.mnc}};
    uri += "?plmn-id=" + url_encode(serving.dump());
    send_http_request(
        uri, oai::common::sbi::method_e::GET, "", response_data, response_code,
        amf_cfg->support_features.http_version);
    Logger::amf_sbi().info(
        "UDM NSSAI retrieval returned HTTP %u", response_code);
  } else {
    Logger::amf_sbi().error(
        "No usable home UDM route; refusing visited UDM fallback");
  }
  if (itti_msg.promise_id > 0) {
    amf_app_inst->trigger_process_response(
        itti_msg.promise_id, {{kSbiResponseHttpResponseCode, response_code},
                              {kSbiResponseJsonData, response_data}});
  }
}

//------------------------------------------------------------------------------
void amf_sbi::handle_itti_message(
    itti_sbi_network_slice_selection_information& itti_msg) {
  Logger::amf_sbi().debug(
      "Send Network Slice Selection Information Request to NSSF");

  std::string uri =
      amf_sbi_helper::get_nssf_network_slice_selection_information_uri(
          amf_cfg->nssf_addr);

  // Slice Info Request For Registration
  nlohmann::json slice_info = {};
  to_json(slice_info, itti_msg.slice_info);
  // TODO: home-plmn-id
  // nlohmann::json home_plmn_id = {};
  // home_plmn_id["mcc"]         = itti_msg.tai.plmn.mcc;
  // home_plmn_id["mnc"]         = itti_msg.tai.plmn.mnc;

  // TAI
  nlohmann::json tai   = {};
  tai["plmnId"]["mcc"] = itti_msg.tai.plmn.mcc;
  tai["plmnId"]["mnc"] = itti_msg.tai.plmn.mnc;
  tai["tac"]           = std::to_string(itti_msg.tai.tac);

  std::string parameters = {};
  parameters =
      "?nf-type=AMF&nf-id=" + url_encode(amf_app_inst->get_nf_instance()) +
      "&slice-info-request-for-registration=" + url_encode(slice_info.dump()) +
      "&tai=" + url_encode(tai.dump());
  //"?home-plmn-id=" + home_plmn_id.dump();
  uri += parameters;

  nlohmann::json response_json = {};
  uint32_t response_code       = 0;

  send_http_request(
      uri, oai::common::sbi::method_e::GET, "", response_json, response_code,
      amf_cfg->support_features.http_version);

  nlohmann::json response_data                = {};
  response_data[kSbiResponseHttpResponseCode] = response_code;
  response_data[kSbiResponseJsonData]         = response_json;

  // Notify to the result
  if (itti_msg.promise_id > 0) {
    amf_app_inst->trigger_process_response(itti_msg.promise_id, response_data);
    return;
  }

  return;
}

//------------------------------------------------------------------------------
void amf_sbi::handle_itti_message(
    itti_sbi_network_slice_selection_discovery& itti_msg) {
  // Get NRF info from NSSF
  Logger::amf_sbi().debug(
      "Send Network Slice Selection Discovery Request to NSSF");
  nlohmann::json response_json = {};
  uint32_t response_code       = 0;

  // For now, using the existing API to get list of NRFs
  get_network_slice_information(
      itti_msg.snssai, itti_msg.plmn, std::nullopt, itti_msg.nf_instance_id,
      response_json, response_code);
  nlohmann::json response_data                = {};
  response_data[kSbiResponseHttpResponseCode] = response_code;
  if (!response_json.is_null())
    response_data[kSbiResponseJsonData] = response_json;

  // Notify to the result
  if (itti_msg.promise_id > 0) {
    amf_app_inst->trigger_process_response(itti_msg.promise_id, response_data);
    return;
  }
}

//------------------------------------------------------------------------------
void amf_sbi::handle_itti_message(itti_sbi_n1_message_notify& itti_msg) {
  Logger::amf_sbi().debug("Send N1 Message Notify to the target AMF ");

  std::string uri = itti_msg.target_amf_uri + "/ue-contexts/" + itti_msg.supi +
                    "/n1-message-notify";

  // Validate the URL before using it
  if (!is_allowed_uri(uri)) {
    Logger::amf_sbi().warn(
        "Aborting N1 Message Notify: target AMF URI rejected by SSRF policy");
    return;
  }

  nlohmann::json json_data = {};
  json_data[oai::utils::N1_SM_CONTENT_ID]["contentId"] =
      oai::utils::N1_SM_CONTENT_ID;
  std::string json_part = json_data.dump();

  std::string n1sm_msg = {};
  amf_conv::octet_stream_2_hex_stream(
      (uint8_t*) bdata(itti_msg.registration_request),
      blength(itti_msg.registration_request), n1sm_msg);

  uint32_t response_code = 0;
  std::string n2sm_msg   = {};

  send_http_request(
      uri, json_part, n1sm_msg, n2sm_msg,
      amf_cfg->support_features.http_version, response_code);

  // TODO: handle response
  return;
}

//------------------------------------------------------------------------------
void amf_sbi::handle_itti_message(itti_sbi_n2_info_notify& itti_msg) {
  Logger::amf_sbi().debug("Send N2 Info Notify to the subscribed NF");

  nlohmann::json json_data = {};
  to_json(json_data, itti_msg.n2_info_notification);
  std::string json_part = json_data.dump();

  std::string n2_info_msg = {};
  amf_conv::octet_stream_2_hex_stream(
      (uint8_t*) bdata(itti_msg.n2_info.value()),
      blength(itti_msg.n2_info.value()), n2_info_msg);

  uint32_t response_code = 0;
  std::string n1sm_msg   = {};

  // Validate the URL before using it
  if (!is_allowed_uri(itti_msg.nf_uri)) {
    Logger::amf_sbi().warn(
        "Aborting N2 Info Notify: NF URI rejected by SSRF policy");
    return;
  }

  send_http_request(
      itti_msg.nf_uri, json_part, n1sm_msg, n2_info_msg,
      amf_cfg->support_features.http_version, response_code);

  if (response_code == oai::common::sbi::http_status_code::NO_CONTENT) {
    Logger::amf_sbi().debug("Sent notification successfully!");
  }
  return;
}

//------------------------------------------------------------------------------
void amf_sbi::handle_itti_message(itti_sbi_nf_instance_discovery& itti_msg) {
  Logger::amf_sbi().debug("Send NF Instance Discovery to NRF ");

  nlohmann::json json_data = {};
  std::string uri          = itti_msg.nrf_amf_set;

  // TODO: remove hardcoded values
  uri += "?target-nf-type=AMF&requester-nf-type=AMF";

  nlohmann::json response_data = {};
  uint32_t response_code       = 0;

  send_http_request(
      uri, oai::common::sbi::method_e::GET, "", response_data, response_code,
      amf_cfg->support_features.http_version);

  // Notify to the result
  if (itti_msg.promise_id > 0) {
    amf_app_inst->trigger_process_response(itti_msg.promise_id, response_data);
    return;
  }
}

//------------------------------------------------------------------------------
void amf_sbi::handle_itti_message(
    itti_sbi_register_nf_instance_request& itti_msg) {
  Logger::amf_sbi().debug("Send NF Instance Registration to NRF");
  nlohmann::json json_data = {};
  itti_msg.profile.to_json(json_data);

  std::string body             = json_data.dump();
  nlohmann::json response_data = {};
  uint32_t response_code       = 0;

  send_http_request(
      itti_msg.nrf_uri, oai::common::sbi::method_e::PUT, body, response_data,
      response_code, amf_cfg->support_features.http_version);

  // Send response to APP to process
  std::shared_ptr<itti_sbi_register_nf_instance_response> itti_msg_response =
      std::make_shared<itti_sbi_register_nf_instance_response>(
          TASK_AMF_SBI, TASK_AMF_APP);
  itti_msg_response->http_response_code = response_code;
  itti_msg_response->nrf_uri            = itti_msg.nrf_uri;

  if ((response_code == oai::common::sbi::http_status_code::CREATED) or
      (response_code == oai::common::sbi::http_status_code::OK)) {
    Logger::amf_sbi().debug("NFRegistration, got successful response from NRF");
    Logger::amf_sbi().debug("Registered AMF profile (from NRF)");
    itti_msg_response->profile.from_json(response_data);
  }

  int ret = itti_inst->send_msg(itti_msg_response);
  if (RETURNok != ret) {
    Logger::amf_sbi().error(
        "Could not send ITTI message %s to task TASK_AMF_APP",
        itti_msg_response->get_msg_name());
  }
}

//------------------------------------------------------------------------------
void amf_sbi::handle_itti_message(
    itti_sbi_update_nf_instance_request& itti_msg) {
  Logger::amf_sbi().debug("Send NF Update to NRF");
  nlohmann::json json_data = nlohmann::json::array();
  for (auto i : itti_msg.patch_items) {
    nlohmann::json item = {};
    to_json(item, i);
    json_data.push_back(item);
  }
  nlohmann::json response_data = {};
  uint32_t response_code       = 0;

  send_http_request(
      itti_msg.nrf_uri, oai::common::sbi::method_e::PATCH, json_data.dump(),
      response_data, response_code, amf_cfg->support_features.http_version);

  // Send response to APP to process
  std::shared_ptr<itti_sbi_update_nf_instance_response> itti_msg_response =
      std::make_shared<itti_sbi_update_nf_instance_response>(
          TASK_AMF_SBI, TASK_AMF_APP);
  itti_msg_response->http_response_code = response_code;
  itti_msg_response->amf_instance_id    = itti_msg.amf_instance_id;
  itti_msg_response->nrf_uri            = itti_msg.nrf_uri;

  int ret = itti_inst->send_msg(itti_msg_response);
  if (RETURNok != ret) {
    Logger::amf_sbi().error(
        "Could not send ITTI message %s to task TASK_AMF_APP",
        itti_msg_response->get_msg_name());
  }
}

//------------------------------------------------------------------------------
void amf_sbi::handle_itti_message(
    itti_sbi_deregister_nf_instance_request& itti_msg) {
  Logger::amf_sbi().debug("Send NF Deregistration to NRF ");

  nlohmann::json response_data = {};
  uint32_t response_code       = 0;

  send_http_request(
      itti_msg.nrf_uri, oai::common::sbi::method_e::DELETE, "", response_data,
      response_code, amf_cfg->support_features.http_version);

  // Send response to APP to process
  std::shared_ptr<itti_sbi_deregister_nf_instance_response> itti_msg_response =
      std::make_shared<itti_sbi_deregister_nf_instance_response>(
          TASK_AMF_SBI, TASK_AMF_APP);
  itti_msg_response->amf_instance_id    = itti_msg.amf_instance_id;
  itti_msg_response->http_response_code = response_code;
  itti_msg_response->nrf_uri            = itti_msg.nrf_uri;

  // TODO: Response code 307/308
  int ret = itti_inst->send_msg(itti_msg_response);
  if (RETURNok != ret) {
    Logger::amf_sbi().error(
        "Could not send ITTI message %s to task TASK_AMF_APP",
        itti_msg_response->get_msg_name());
  }
}

//------------------------------------------------------------------------------
void amf_sbi::handle_itti_message(
    itti_sbi_determine_location_request& itti_msg) {
  Logger::amf_sbi().debug("Send Determine Location Request to LMF ");

  std::string uri =
      amf_sbi_helper::get_lmf_determine_location_uri(amf_cfg->lmf_addr);

  std::string body             = itti_msg.input_data.dump();
  uint32_t response_code       = 0;
  nlohmann::json response_json = {};

  send_http_request(
      uri, oai::common::sbi::method_e::POST, body, response_json, response_code,
      amf_cfg->support_features.http_version);

  nlohmann::json response_data                = {};
  response_data[kSbiResponseHttpResponseCode] = response_code;
  response_data[kSbiResponseJsonData]         = response_json;

  // Notify to the result
  if (itti_msg.promise_id > 0) {
    amf_app_inst->trigger_process_response(itti_msg.promise_id, response_data);
    return;
  }
}

//------------------------------------------------------------------------------
bool amf_sbi::route_udm_request(oai::http::request& request) {
  const auto local = amf_cfg->udm_addr.uri_root;
  if (request.uri.rfind(local + "/nudm-", 0) == 0) {
    const auto version_end = request.uri.find('/', local.size() + 1);
    const auto supi_start  = request.uri.find('/', version_end + 1);
    const auto supi_end    = request.uri.find('/', supi_start + 1);
    if (supi_start == std::string::npos || supi_end == std::string::npos)
      return false;
    const auto supi =
        request.uri.substr(supi_start + 1, supi_end - supi_start - 1);
    std::shared_ptr<nas_context> nc;
    if (!amf_n1_inst->supi_2_nas_context(supi, nc)) return false;
    if (nc->home_mcc != nc->serving_mcc || nc->home_mnc != nc->serving_mnc) {
      auto endpoint = amf_cfg->udm_addr;
      std::vector<std::string> aliases;
      const auto service =
          request.uri.find("/nudm-uecm/") != std::string::npos ? "nudm-uecm" :
                                                                 "nudm-sdm";
      if (!discover_home_nf(
              "UDM", service, nc->home_mcc, nc->home_mnc, nc->serving_mcc,
              nc->serving_mnc, endpoint, aliases))
        return false;
      request.uri = endpoint.uri_root + request.uri.substr(local.size());
    }
  }
  for (const auto& root : m_roaming_nf_roots) {
    if (request.uri.rfind(root + "/", 0) == 0) {
      request.uri =
          amf_cfg->local_sepp_api_root() + request.uri.substr(root.size());
      request.headers["3gpp-Sbi-Target-apiRoot"] = root;
      Logger::amf_sbi().info(
          "Route roaming NF request through local SEPP %s",
          request.uri.c_str());
      break;
    }
  }
  return true;
}

bool amf_sbi::lbo_allowed(
    const std::string& supi, const snssai_t& slice, const plmn_t& serving,
    const std::string& dnn) {
  auto uri =
      amf_sbi_helper::get_udm_smf_selection_subscription_data_retrieval_uri(
          amf_cfg->udm_addr, supi);
  uri += "?plmn-id=" +
         nlohmann::json({{"mcc", serving.mcc}, {"mnc", serving.mnc}}).dump();
  oai::http::response response;
  if (!send_http_request(uri, oai::common::sbi::method_e::GET, "", response) ||
      response.status_code != 200)
    return false;
  try {
    const auto data   = nlohmann::json::parse(response.body);
    const auto& infos = data.at("subscribedSnssaiInfos");
    std::string key   = std::to_string(slice.sst);
    if (!slice.sd.empty()) key += "-" + to_lower_copy(slice.sd);
    for (auto it = infos.begin(); it != infos.end(); ++it) {
      if (to_lower_copy(it.key()) != key) continue;
      for (const auto& info : it.value().at("dnnInfos")) {
        if (info.value("dnn", "") == dnn &&
            info.value("lboRoamingAllowed", false)) {
          Logger::amf_sbi().info(
              "Home subscription permits LBO for DNN %s, slice %s", dnn.c_str(),
              key.c_str());
          return true;
        }
      }
    }
  } catch (const std::exception& e) {
    Logger::amf_sbi().warn("Invalid SMF selection subscription: %s", e.what());
  }
  return false;
}

bool amf_sbi::discover_home_nf(
    const std::string& nf_type, const std::string& service_name,
    const std::string& home_mcc, const std::string& home_mnc,
    const std::string& serving_mcc, const std::string& serving_mnc,
    nf_addr_t& endpoint, std::vector<std::string>& selected_aliases) {
  bool selected = false;
  std::string selected_root;
  auto remember_nf = [&](const std::string& root, const nlohmann::json& nf) {
    selected_root    = root;
    selected_aliases = {root};
    // Some NFs advertise an FQDN but return resource links using an IP from
    // the same NF profile. Resolve those aliases back to the selected FQDN
    // so confirmation still crosses the SEPP boundary.
    const auto host_start = root.find("://") + 3;
    const auto host_end   = root.find_first_of(":/", host_start);
    if (nf.contains("ipv4Addresses") && nf["ipv4Addresses"].is_array()) {
      for (const auto& address : nf["ipv4Addresses"]) {
        if (!address.is_string()) continue;
        const auto ip = address.get<std::string>();
        struct in_addr parsed;
        if (inet_pton(AF_INET, ip.c_str(), &parsed) != 1) continue;
        selected_aliases.push_back(
            root.substr(0, host_start) + ip +
            (host_end == std::string::npos ? "" : root.substr(host_end)));
      }
    }
    m_roaming_nf_roots.insert(root);
  };
  {
    // 3GPP TS 23.501 clauses 6.3.4 (AUSF) and 6.3.8 (UDM), 3GPP TS 29.510
    // clause 5.3.2.2.3: discover the home NF through our NRF. Never guess the
    // MNC width from the SUPI or fall back to a local NF.
    selected = false;
    if (amf_cfg->is_home_plmn_allowed(
            home_mcc, home_mnc, serving_mcc, serving_mnc) &&
        !amf_cfg->local_sepp_api_root().empty()) {
      std::string discovery;
      amf_sbi_helper::get_nrf_disc_search_nf_instances_uri(
          amf_cfg->nrf_addr, discovery);
      const auto target =
          nlohmann::json::array({{{"mcc", home_mcc}, {"mnc", home_mnc}}});
      const auto requester =
          nlohmann::json::array({{{"mcc", serving_mcc}, {"mnc", serving_mnc}}});
      discovery += "?target-nf-type=" + url_encode(nf_type) +
                   "&requester-nf-type=AMF"
                   "&service-names=" +
                   url_encode(service_name) +
                   "&target-plmn-list=" + url_encode(target.dump()) +
                   "&requester-plmn-list=" + url_encode(requester.dump());
      nlohmann::json result;
      uint32_t status = 0;
      if (send_http_request(
              discovery, oai::common::sbi::method_e::GET, "", result, status,
              amf_cfg->support_features.http_version) &&
          status == 200 && result.contains("nfInstances") &&
          result["nfInstances"].is_array()) {
        try {
          for (const auto& nf : result["nfInstances"]) {
            if (nf.value("nfType", "") != nf_type ||
                nf.value("nfStatus", "") != "REGISTERED")
              continue;
            if (nf.contains("plmnList") &&
                std::find(
                    nf["plmnList"].begin(), nf["plmnList"].end(), target[0]) ==
                    nf["plmnList"].end())
              continue;
            // NF-instance-level discovery is valid when service endpoints are
            // not advertised (nfServices is optional in the NFProfile, 3GPP
            // TS 29.510 clause 6.2.6.2.3). Use the configured NF transport
            // defaults with the discovered FQDN; never the configured local NF
            // host.
            if (!nf.contains("nfServices") || nf["nfServices"].empty()) {
              const auto host = nf.value("fqdn", "");
              const auto port =
                  amf_cfg->get_nf(to_lower_copy(nf_type))->get_sbi().get_port();
              if (!std::regex_match(host, std::regex("[A-Za-z0-9.-]+")) ||
                  port == 0 || port > 65535)
                continue;
              const auto scheme_end = endpoint.uri_root.find("://");
              if (scheme_end == std::string::npos) continue;
              const auto scheme = endpoint.uri_root.substr(0, scheme_end);
              if (scheme != "http" && scheme != "https") continue;
              selected_root =
                  scheme + "://" + host + ":" + std::to_string(port);
              endpoint.uri_root = selected_root;
              remember_nf(selected_root, nf);
              selected = true;
              Logger::amf_sbi().info(
                  "Selected home %s %s via local NRF and SEPP (configured "
                  "transport)",
                  nf_type.c_str(), selected_root.c_str());
              break;
            }
            for (const auto& service : nf["nfServices"]) {
              if (service.value("serviceName", "") != service_name ||
                  service.value("nfServiceStatus", "") != "REGISTERED")
                continue;
              bool supported_version = false;
              for (const auto& version : service.at("versions"))
                supported_version |= version.value("apiVersionInUri", "") ==
                                     endpoint.api_version;
              if (!supported_version) continue;
              const std::string scheme = service.value("scheme", "");
              if (scheme != "http" && scheme != "https") continue;
              std::string root = service.value("apiPrefix", "");
              if (root.empty()) {
                std::string host = service.value("fqdn", nf.value("fqdn", ""));
                unsigned port    = scheme == "https" ? 443 : 80;
                if (service.contains("ipEndPoints") &&
                    !service["ipEndPoints"].empty()) {
                  const auto& endpoint = service["ipEndPoints"][0];
                  port                 = endpoint.value("port", port);
                  if (host.empty()) host = endpoint.value("ipv4Address", "");
                }
                if (!std::regex_match(host, std::regex("[A-Za-z0-9.-]+")) ||
                    port == 0 || port > 65535)
                  continue;
                root = scheme + "://" + host + ":" + std::to_string(port);
              }
              while (!root.empty() && root.back() == '/') root.pop_back();
              if (!std::regex_match(
                      root, std::regex("https?://[A-Za-z0-9.-]+(:[0-9]+)?(/"
                                       "[A-Za-z0-9._~/-]+)?")))
                continue;
              remember_nf(root, nf);
              endpoint.uri_root = root;
              selected          = true;
              Logger::amf_sbi().info(
                  "Selected home %s %s via local NRF and SEPP", nf_type.c_str(),
                  root.c_str());
              break;
            }
            if (selected) break;
          }
        } catch (const std::exception& e) {
          Logger::amf_sbi().warn(
              "Invalid home NF discovery response: %s", e.what());
        }
      }
    }
  }
  return selected;
}

void amf_sbi::handle_itti_message(
    itti_sbi_ue_authentication_request& itti_msg) {
  Logger::amf_sbi().debug("Send UE Authentication Request to AUSF ");

  nlohmann::json json_data = {};
  to_json(json_data, itti_msg.auth_info);
  std::string uri =
      amf_sbi_helper::get_ausf_ue_authentications_uri(amf_cfg->ausf_addr);

  std::string body             = json_data.dump();
  nlohmann::json response_json = {};
  uint32_t response_code       = 0;

  const bool roaming = itti_msg.home_mcc != itti_msg.serving_mcc ||
                       itti_msg.home_mnc != itti_msg.serving_mnc;
  bool selected = !roaming;
  std::string selected_root;
  std::vector<std::string> selected_aliases;
  if (roaming) {
    auto endpoint = amf_cfg->ausf_addr;
    selected      = discover_home_nf(
        "AUSF", "nausf-auth", itti_msg.home_mcc, itti_msg.home_mnc,
        itti_msg.serving_mcc, itti_msg.serving_mnc, endpoint, selected_aliases);
    if (selected) {
      selected_root = endpoint.uri_root;
      uri           = amf_sbi_helper::get_ausf_ue_authentications_uri(endpoint);
    }
  }
  if (selected) {
    send_http_request(
        uri, oai::common::sbi::method_e::POST, body, response_json,
        response_code, amf_cfg->support_features.http_version);
    if (roaming && response_json.contains("_links")) {
      // Authentication confirmation must remain on the discovered AUSF route
      // (5G AKA confirmation, 3GPP TS 29.509 clause 5.2.2.2.2).
      bool valid_links = response_json["_links"].is_object();
      for (auto& link : response_json["_links"]) {
        if (!link.is_object() || !link.contains("href") ||
            !link["href"].is_string()) {
          valid_links = false;
          break;
        }
        const auto href = link["href"].get<std::string>();
        bool matched    = false;
        for (const auto& alias : selected_aliases) {
          if (href.rfind(alias + "/", 0) == 0) {
            link["href"] = selected_root + href.substr(alias.size());
            matched      = true;
            break;
          }
        }
        if (!matched) {
          valid_links = false;
          break;
        }
      }
      if (!valid_links) {
        response_code = 502;
        response_json = {};
      }
    }
  } else {
    response_code = 503;
    response_json = {{"status", 503}, {"cause", "NF_DISCOVERY_FAILURE"}};
    Logger::amf_sbi().error(
        "No usable home AUSF route; refusing local AUSF fallback");
  }

  nlohmann::json response_data                = {};
  response_data[kSbiResponseHttpResponseCode] = response_code;
  response_data[kSbiResponseJsonData]         = response_json;

  // Notify to the result
  if (itti_msg.promise_id > 0) {
    amf_app_inst->trigger_process_response(itti_msg.promise_id, response_data);
    return;
  }
}

//------------------------------------------------------------------------------
void amf_sbi::handle_itti_message(
    itti_sbi_ue_authentication_confirmation& itti_msg) {
  Logger::amf_sbi().debug("Send UE Authentication Confirmation to AUSF ");

  std::string body = itti_msg.confirmation_data.dump();

  nlohmann::json response_json = {};
  uint32_t response_code       = 0;
  send_http_request(
      itti_msg.uri, oai::common::sbi::method_e::PUT, body, response_json,
      response_code, amf_cfg->support_features.http_version);

  nlohmann::json response_data                = {};
  response_data[kSbiResponseHttpResponseCode] = response_code;
  response_data[kSbiResponseJsonData]         = response_json;

  // Notify to the result
  if (itti_msg.promise_id > 0) {
    amf_app_inst->trigger_process_response(itti_msg.promise_id, response_data);
    return;
  }
}

//------------------------------------------------------------------------------
void amf_sbi::handle_itti_message(itti_sbi_register_with_udm& itti_msg) {
  Logger::amf_sbi().debug("Send AMF Registration for 3GPP Access towards UDM");

  std::string body = itti_msg.registration_data.dump();
  std::string uri  = amf_sbi_helper::get_udm_amf_3gpp_access_registration_uri(
      amf_cfg->udm_addr, itti_msg.supi);

  nlohmann::json response_json      = {};
  uint32_t response_code            = 0;
  oai::http::response http_response = {};
  send_http_request(uri, oai::common::sbi::method_e::PUT, body, http_response);

  nlohmann::json response_data                = {};
  response_data[kSbiResponseHttpResponseCode] = http_response.status_code;
  response_data[kSbiResponseJsonData]         = http_response.get_json();

  if (auto loc_header = http_response.headers.find("location");
      loc_header != http_response.headers.end()) {
    Logger::amf_sbi().info(
        "Location of the created resource: %s", loc_header->second.c_str());
    response_data[kSbiResponseHeaderLocation] = loc_header->second;
  }

  // Send response to APP to process
  if ((http_response.status_code == oai::common::sbi::http_status_code::OK) or
      (http_response.status_code ==
       oai::common::sbi::http_status_code::CREATED) or
      (http_response.status_code ==
       oai::common::sbi::http_status_code::ACCEPTED)) {
    std::shared_ptr<itti_sbi_register_with_udm_response> itti_msg_response =
        std::make_shared<itti_sbi_register_with_udm_response>(
            TASK_AMF_SBI, TASK_AMF_APP);
    itti_msg_response->response_data = response_data;

    int ret = itti_inst->send_msg(itti_msg_response);
    if (RETURNok != ret) {
      Logger::amf_sbi().error(
          "Could not send ITTI message %s to task TASK_AMF_APP",
          itti_msg_response->get_msg_name());
    }
  }
}

//------------------------------------------------------------------------------
void amf_sbi::handle_itti_message(itti_sbi_retrieve_am_data& itti_msg) {
  Logger::amf_sbi().debug(
      "Send Access and Mobility Subscription Data Retrieval towards UDM");

  std::string uri = amf_sbi_helper::get_udm_am_data_retrieval_uri(
      amf_cfg->udm_addr, itti_msg.supi);
  nlohmann::json plmn_id = {};
  to_json(plmn_id, itti_msg.plmn_id);
  std::string parameters = {};
  parameters             = "?plmn-id=" + url_encode(plmn_id.dump());
  uri += parameters;

  oai::http::response http_response = {};
  send_http_request(uri, oai::common::sbi::method_e::GET, "", http_response);

  nlohmann::json response_data                = {};
  response_data[kSbiResponseHttpResponseCode] = http_response.status_code;
  response_data[kSbiResponseJsonData]         = http_response.get_json();
  // TODO: process headers (Cache-Control, ETag, Last-Modified)

  /*
  // Send response to APP to process
  if (http_response.status_code == oai::common::sbi::http_status_code::OK) {
    std::shared_ptr<itti_sbi_retrieve_am_data_response> itti_msg_response =
        std::make_shared<itti_sbi_retrieve_am_data_response>(
            TASK_AMF_SBI, TASK_AMF_APP);
    itti_msg_response->response_data = response_data;

    int ret = itti_inst->send_msg(itti_msg_response);
    if (RETURNok != ret) {
      Logger::amf_sbi().error(
          "Could not send ITTI message %s to task TASK_AMF_APP",
          itti_msg_response->get_msg_name());
    }
  }
  */
  // Notify to the result
  if (itti_msg.promise_id > 0) {
    amf_app_inst->trigger_process_response(itti_msg.promise_id, response_data);
    return;
  }
}

//------------------------------------------------------------------------------
void amf_sbi::handle_itti_message(
    itti_sbi_retrieve_smf_selection_subscription_data& itti_msg) {
  Logger::amf_sbi().debug(
      "Send SMF Selection Subscription Data Retrieval towards UDM");

  std::string uri =
      amf_sbi_helper::get_udm_smf_selection_subscription_data_retrieval_uri(
          amf_cfg->udm_addr, itti_msg.supi);
  nlohmann::json plmn_id = {};
  to_json(plmn_id, itti_msg.plmn_id);
  std::string parameters = {};
  parameters             = "?plmn-id=" + url_encode(plmn_id.dump());
  uri += parameters;

  oai::http::response http_response = {};
  send_http_request(uri, oai::common::sbi::method_e::GET, "", http_response);

  nlohmann::json response_data                = {};
  response_data[kSbiResponseHttpResponseCode] = http_response.status_code;
  response_data[kSbiResponseJsonData]         = http_response.get_json();
  // TODO: process headers (Cache-Control, ETag, Last-Modified)

  // Send response to APP to process
  if (http_response.status_code == oai::common::sbi::http_status_code::OK) {
    std::shared_ptr<itti_sbi_retrieve_smf_selection_subscription_data_response>
        itti_msg_response = std::make_shared<
            itti_sbi_retrieve_smf_selection_subscription_data_response>(
            TASK_AMF_SBI, TASK_AMF_APP);
    itti_msg_response->supi          = itti_msg.supi;
    itti_msg_response->response_data = response_data;

    int ret = itti_inst->send_msg(itti_msg_response);
    if (RETURNok != ret) {
      Logger::amf_sbi().error(
          "Could not send ITTI message %s to task TASK_AMF_APP",
          itti_msg_response->get_msg_name());
    }
  }
}

//------------------------------------------------------------------------------
void amf_sbi::handle_itti_message(itti_sbi_pcf_discovery& itti_msg) {
  Logger::amf_sbi().debug("Send PCF Discovery to NRF");

  // Get NRF info from configuration file if available
  std::string nrf_uri = {};

  amf_sbi_helper::get_nrf_disc_search_nf_instances_uri(
      amf_cfg->nrf_addr, nrf_uri);
  // TODO: get NRF from NSSF

  nlohmann::json plmn_id = {};
  to_json(plmn_id, itti_msg.plmn_id);
  // TODO: support parameters PLMN ID, SNSSAI,
  nrf_uri += "?target-nf-type=PCF&requester-nf-type=AMF";

  oai::http::response http_response = {};
  send_http_request(
      nrf_uri, oai::common::sbi::method_e::GET, "", http_response);

  nlohmann::json response_data                = {};
  response_data[kSbiResponseHttpResponseCode] = http_response.status_code;
  response_data[kSbiResponseJsonData]         = http_response.get_json();

  // Notify to the result
  if (itti_msg.promise_id > 0) {
    amf_app_inst->trigger_process_response(itti_msg.promise_id, response_data);
  }
}

//------------------------------------------------------------------------------
void amf_sbi::handle_itti_message(itti_sbi_am_policy_association& itti_msg) {
  Logger::amf_sbi().debug("Send AM Policy Association to PCF");

  std::string supi               = itti_msg.policy_assoc_req.getSupi();
  std::shared_ptr<ue_context> uc = amf_app_inst->get_ue_context(supi);
  if (!uc) {
    Logger::amf_sbi().warn(
        "No UE context available for supi %s, cannot send AM Policy "
        "Association to PCF",
        supi);
    return;
  }

  std::string uri =
      amf_sbi_helper::get_pcf_am_policy_association_uri(uc->pcf_addr);

  nlohmann::json json_data = {};
  to_json(json_data, itti_msg.policy_assoc_req);

  std::string body             = json_data.dump();
  nlohmann::json response_json = {};
  uint32_t response_code       = 0;

  oai::http::response http_response = {};
  send_http_request(uri, oai::common::sbi::method_e::POST, body, http_response);

  nlohmann::json response_data                = {};
  response_data[kSbiResponseHttpResponseCode] = http_response.status_code;
  response_data[kSbiResponseJsonData]         = http_response.get_json();

  // Send response to APP to process
  if (http_response.status_code ==
      oai::common::sbi::http_status_code::CREATED) {
    std::shared_ptr<itti_sbi_am_policy_association_response> itti_msg_response =
        std::make_shared<itti_sbi_am_policy_association_response>(
            TASK_AMF_SBI, TASK_AMF_APP);
    itti_msg_response->supi          = supi;
    itti_msg_response->response_data = response_data;

    if (auto loc_header = http_response.headers.find("location");
        loc_header != http_response.headers.end()) {
      Logger::amf_sbi().info(
          "Location of the created resource: %s", loc_header->second.c_str());
      response_data[kSbiResponseHeaderLocation] = loc_header->second;
    }

    int ret = itti_inst->send_msg(itti_msg_response);
    if (RETURNok != ret) {
      Logger::amf_sbi().error(
          "Could not send ITTI message %s to task TASK_AMF_APP",
          itti_msg_response->get_msg_name());
    }
  }
  return;
}

//------------------------------------------------------------------------------
void amf_sbi::handle_itti_message(
    itti_sbi_am_policy_association_termination& itti_msg) {
  Logger::amf_sbi().debug("Send AM Policy Association Termination to PCF");

  std::shared_ptr<ue_context> uc = amf_app_inst->get_ue_context(itti_msg.supi);
  if (!uc) {
    Logger::amf_sbi().warn(
        "No UE context available for supi %s, cannot send AM Policy "
        "Association Termination to PCF",
        itti_msg.supi);
    return;
  }

  nlohmann::json response_json      = {};
  uint32_t response_code            = 0;
  oai::http::response http_response = {};

  send_http_request(
      uc->policy_association_location, oai::common::sbi::method_e::POST, "",
      http_response);

  nlohmann::json response_data                = {};
  response_data[kSbiResponseHttpResponseCode] = http_response.status_code;

  // Send response to APP to process
  if (http_response.status_code ==
      oai::common::sbi::http_status_code::NO_CONTENT) {
    std::shared_ptr<itti_sbi_am_policy_association_termination_response>
        itti_msg_response = std::make_shared<
            itti_sbi_am_policy_association_termination_response>(
            TASK_AMF_SBI, TASK_AMF_APP);
    itti_msg_response->supi          = uc->supi;
    itti_msg_response->response_data = response_data;

    int ret = itti_inst->send_msg(itti_msg_response);
    if (RETURNok != ret) {
      Logger::amf_sbi().error(
          "Could not send ITTI message %s to task TASK_AMF_APP",
          itti_msg_response->get_msg_name());
    }
  }
  return;
}

//------------------------------------------------------------------------------
void amf_sbi::handle_itti_message(
    itti_sbi_am_policy_association_update& itti_msg) {
  Logger::amf_sbi().debug("Send AM Policy Association Update to PCF");

  std::shared_ptr<ue_context> uc = amf_app_inst->get_ue_context(itti_msg.supi);
  if (!uc) {
    Logger::amf_sbi().warn(
        "No UE context available for supi %s, cannot send AM Policy "
        "Association Update to PCF",
        itti_msg.supi);
    return;
  }

  std::string uri = uc->policy_association_location + "/update";

  nlohmann::json json_data = {};
  to_json(json_data, itti_msg.policy_assoc_update_req);

  std::string body             = json_data.dump();
  nlohmann::json response_json = {};
  uint32_t response_code       = 0;

  oai::http::response http_response = {};

  send_http_request(uri, oai::common::sbi::method_e::POST, body, http_response);

  nlohmann::json response_data                = {};
  response_data[kSbiResponseHttpResponseCode] = http_response.status_code;
  response_data[kSbiResponseJsonData]         = http_response.get_json();

  // Send response to APP to process
  if (http_response.status_code == oai::common::sbi::http_status_code::OK) {
    std::shared_ptr<itti_sbi_am_policy_association_update_response>
        itti_msg_response =
            std::make_shared<itti_sbi_am_policy_association_update_response>(
                TASK_AMF_SBI, TASK_AMF_APP);
    itti_msg_response->supi          = itti_msg.supi;
    itti_msg_response->response_data = response_data;

    int ret = itti_inst->send_msg(itti_msg_response);
    if (RETURNok != ret) {
      Logger::amf_sbi().error(
          "Could not send ITTI message %s to task TASK_AMF_APP",
          itti_msg_response->get_msg_name());
    }
  }
  return;
}

//------------------------------------------------------------------------------
void amf_sbi::handle_itti_message(
    itti_sbi_am_policy_association_retrieval& itti_msg) {
  Logger::amf_sbi().debug("Send AM Policy Association Retrieval to PCF");
  std::shared_ptr<ue_context> uc = amf_app_inst->get_ue_context(itti_msg.supi);
  if (!uc) {
    Logger::amf_sbi().warn(
        "No UE context available for supi %s, cannot send AM Policy "
        "Association Retrieval to PCF",
        itti_msg.supi);
    return;
  }

  nlohmann::json response_json      = {};
  uint32_t response_code            = 0;
  oai::http::response http_response = {};

  send_http_request(
      uc->policy_association_location, oai::common::sbi::method_e::GET, "",
      http_response);

  nlohmann::json response_data                = {};
  response_data[kSbiResponseHttpResponseCode] = http_response.status_code;

  // Send response to APP to process
  if (http_response.status_code == oai::common::sbi::http_status_code::OK) {
    std::shared_ptr<itti_sbi_am_policy_association_termination_response>
        itti_msg_response = std::make_shared<
            itti_sbi_am_policy_association_termination_response>(
            TASK_AMF_SBI, TASK_AMF_APP);
    itti_msg_response->supi          = uc->supi;
    itti_msg_response->response_data = response_data;

    int ret = itti_inst->send_msg(itti_msg_response);
    if (RETURNok != ret) {
      Logger::amf_sbi().error(
          "Could not send ITTI message %s to task TASK_AMF_APP",
          itti_msg_response->get_msg_name());
    }
  }
  return;
}

//------------------------------------------------------------------------------
void amf_sbi::handle_itti_message(
    itti_sbi_ue_context_in_smf_data_retrieval& itti_msg) {
  Logger::amf_sbi().debug("Send UE Context In SMF Data Retrieval to UDM");
  std::shared_ptr<ue_context> uc = amf_app_inst->get_ue_context(itti_msg.supi);
  if (!uc) {
    Logger::amf_sbi().warn(
        "No UE context available for supi %s, cannot send UE Context In SMF "
        "Data Retrieval to UDM",
        itti_msg.supi);
    return;
  }

  std::string uri =
      amf_sbi_helper::get_udm_ue_context_in_smf_data_retrieval_uri(
          amf_cfg->udm_addr, itti_msg.supi);

  nlohmann::json response_json      = {};
  uint32_t response_code            = 0;
  oai::http::response http_response = {};

  send_http_request(uri, oai::common::sbi::method_e::GET, "", http_response);

  nlohmann::json response_data                = {};
  response_data[kSbiResponseHttpResponseCode] = http_response.status_code;

  // Send response to APP to process
  if (http_response.status_code == oai::common::sbi::http_status_code::OK) {
    std::shared_ptr<itti_sbi_ue_context_in_smf_data_retrieval_response>
        itti_msg_response = std::make_shared<
            itti_sbi_ue_context_in_smf_data_retrieval_response>(
            TASK_AMF_SBI, TASK_AMF_APP);
    itti_msg_response->supi          = uc->supi;
    itti_msg_response->response_data = response_data;

    itti_inst->send_msg(itti_msg_response);
  }
  return;
}

//------------------------------------------------------------------------------
bool amf_sbi::smf_selection_from_configuration(
    std::string& smf_uri_root, std::string& smf_api_version) {
  smf_uri_root    = amf_cfg->smf_addr.uri_root;
  smf_api_version = amf_cfg->smf_addr.api_version;
  return true;
}

//------------------------------------------------------------------------------
void amf_sbi::handle_post_sm_context_response_error(
    const long code, const std::string& cause, bstring n1sm,
    const std::string& supi, uint8_t pdu_session_id) {
  oai::utils::output_wrapper::print_buffer(
      "amf_sbi", "N1 SM", (uint8_t*) bdata(n1sm), blength(n1sm));
  itti_n1n2_message_transfer_request* itti_msg =
      new itti_n1n2_message_transfer_request(TASK_AMF_SBI, TASK_AMF_APP);
  itti_msg->n1sm           = bstrcpy(n1sm);
  itti_msg->is_n2sm_set    = false;
  itti_msg->is_n1sm_set    = true;
  itti_msg->supi           = supi;
  itti_msg->pdu_session_id = pdu_session_id;
  itti_msg->is_ppi_set     = false;
  std::shared_ptr<itti_n1n2_message_transfer_request> i =
      std::shared_ptr<itti_n1n2_message_transfer_request>(itti_msg);
  int ret = itti_inst->send_msg(i);
  if (0 != ret) {
    Logger::amf_sbi().error(
        "Could not send ITTI message %s to task TASK_AMF_APP",
        i->get_msg_name());
  }
}

//-----------------------------------------------------------------------------------------------------
bool amf_sbi::discover_smf(
    std::string& smf_uri_root, std::string& smf_api_version,
    const snssai_t& snssai, const plmn_t& plmn, const std::string& dnn,
    const std::string& nrf_uri) {
  Logger::amf_sbi().debug(
      "Send NFDiscovery to NRF to discover the available SMFs");
  bool result          = false;
  std::string smf_addr = {};
  int smf_port         = DEFAULT_HTTP2_PORT;

  nlohmann::json json_data = {};
  std::string uri          = {};

  if (!nrf_uri.empty()) {
    uri = nrf_uri;
  } else {
    amf_sbi_helper::get_nrf_disc_search_nf_instances_uri(
        amf_cfg->nrf_addr, uri);
  }

  // TODO: remove hardcoded values
  uri +=
      "?target-nf-type=SMF&requester-nf-type=AMF&service-names=nsmf-pdusession";
  const auto plmns =
      nlohmann::json::array({{{"mcc", plmn.mcc}, {"mnc", plmn.mnc}}});
  uri += "&target-plmn-list=" + plmns.dump() +
         "&requester-plmn-list=" + plmns.dump();
  uri += "&dnn=" + url_encode(dnn);

  nlohmann::json response_data = {};
  uint32_t response_code       = 0;

  send_http_request(
      uri, oai::common::sbi::method_e::GET, "", response_data, response_code,
      amf_cfg->support_features.http_version);

  if (response_code != oai::common::sbi::http_status_code::OK) {
    Logger::amf_sbi().warn("NFDiscovery, could not get response from NRF");
    result = false;
  } else {
    // Process data to obtain SMF info
    if (response_data.find("nfInstances") != response_data.end()) {
      for (auto& it : response_data["nfInstances"].items()) {
        nlohmann::json instance_json = it.value();
        result                       = false;
        if (instance_json.value("nfType", "") != "SMF" ||
            instance_json.value("nfStatus", "") != "REGISTERED")
          continue;
        if (instance_json.contains("plmnList") &&
            std::find(
                instance_json["plmnList"].begin(),
                instance_json["plmnList"].end(),
                plmns[0]) == instance_json["plmnList"].end())
          continue;
        bool dnn_slice_match = false;
        const auto smf_info_for_selection =
            instance_json.value("smfInfo", nlohmann::json::object());
        const auto slice_infos = smf_info_for_selection.value(
            "sNssaiSmfInfoList", nlohmann::json::array());
        for (const auto& info : slice_infos) {
          oai::_3gpp::model::Snssai advertised;
          from_json(info.at("sNssai"), advertised);
          if (advertised.getSst() != snssai.sst ||
              advertised.getSdInt() != snssai.get_sd_int())
            continue;
          for (const auto& entry : info.at("dnnSmfInfoList"))
            dnn_slice_match |= entry.value("dnn", "") == dnn;
        }
        if (!dnn_slice_match) continue;
        // TODO: convert instance_json to SMF profile
        // TODO: add SMF to the list of available SMF
        // check with sNSSAI
        if (instance_json.find("sNssais") != instance_json.end()) {
          for (auto& s : instance_json["sNssais"].items()) {
            oai::_3gpp::model::Snssai snssai_model;
            from_json(s.value(), snssai_model);
            if (snssai_model.getSst() == snssai.sst &&
                snssai_model.getSdInt() == snssai.get_sd_int()) {
              Logger::amf_sbi().debug(
                  "S-NSSAI [SST- %d, SD -%s] is matched for SMF profile",
                  snssai.sst, snssai.sd.c_str());
              result = true;
              break;  // NSSAI is included in the list of supported slices
                      // from SMF
            }
          }
        }

        if (!result) {
          // Check if SNSSAI info is available in SMF Info
          if (instance_json.find("smfInfo") != instance_json.end()) {
            auto smf_info = instance_json["smfInfo"];
            if (smf_info.find("sNssaiSmfInfoList") != smf_info.end()) {
              for (auto& s : smf_info["sNssaiSmfInfoList"].items()) {
                auto snssai_json = s.value();
                if (snssai_json.find("sNssai") != snssai_json.end()) {
                  oai::_3gpp::model::Snssai snssai_model;
                  from_json(snssai_json["sNssai"], snssai_model);
                  if (snssai_model.getSst() == snssai.sst &&
                      snssai_model.getSdInt() == snssai.get_sd_int()) {
                    Logger::amf_sbi().debug(
                        "S-NSSAI [SST- %d, SD -%s] is matched for SMF "
                        "profile",
                        snssai.sst, snssai.sd.c_str());
                    result = true;
                    break;  // NSSAI is included in the list of supported
                            // slices from SMF
                  }
                }
              }
            }
          }
        }

        if (!result) {
          Logger::amf_sbi().debug("S-NSSAI is not matched for SMF profile");
          // continue;
        }

        // TODO: check DNN
        // TODO: PLMN (need to add plmnList into NRF profile, SMF profile)
        // for now, just IP addr of SMF of the first NF instance
        if (instance_json.find("ipv4Addresses") != instance_json.end()) {
          if (instance_json["ipv4Addresses"].size() > 0)
            smf_addr = instance_json["ipv4Addresses"].at(0).get<std::string>();
        }
        if (instance_json.find("nfServices") != instance_json.end()) {
          if (instance_json["nfServices"].size() > 0) {
            nlohmann::json nf_service = instance_json["nfServices"].at(0);
            // Can check services provided by SMF e.g., SMF PDU session
            if (nf_service.find("ipEndPoints") != nf_service.end() &&
                nf_service["ipEndPoints"].size() > 0) {
              nlohmann::json nf_ip_endpoint = nf_service["ipEndPoints"].at(0);
              if (nf_ip_endpoint.find("port") != nf_ip_endpoint.end()) {
                smf_port = nf_ip_endpoint["port"].get<int>();
              }
            }

            if (nf_service.find("versions") != nf_service.end() &&
                nf_service["versions"].size() > 0) {
              nlohmann::json nf_version = nf_service["versions"].at(0);
              if (nf_version.find("apiVersionInUri") != nf_version.end()) {
                smf_api_version =
                    nf_version["apiVersionInUri"].get<std::string>();
              }
            }
          }
        }

        // Break after first matching SMF instance for requested S-NSSAI
        if (result) break;
      }
    }

    Logger::amf_sbi().debug(
        "NFDiscovery, SMF Info: Addr %s, Port %d, API Version %s",
        smf_addr.c_str(), smf_port, smf_api_version.c_str());
    smf_uri_root = {};
    smf_uri_root.append(smf_addr).append(":").append(std::to_string(smf_port));
  }

  return result;
}

//------------------------------------------------------------------------------
bool amf_sbi::send_http_request(
    const std::string& remote_uri, const std::string& json_data,
    const std::string& n1sm_msg, const std::string& n2sm_msg,
    const std::string& supi, uint8_t pdu_session_id, uint8_t http_version,
    const uint32_t& promise_id) {
  bool request_result = false;

  oai::utils::mime_parser parser           = {};
  std::string body                         = {};
  std::shared_ptr<pdu_session_context> psc = {};
  bool is_multipart                        = true;

  if (!amf_app_inst->get_pdu_session_context(supi, pdu_session_id, psc))
    return false;

  // prepare the body content
  create_multipart_content(json_data, n1sm_msg, n2sm_msg, is_multipart, body);

  oai::http::request http_request =
      http_client_inst->prepare_multipart_request(remote_uri, body);
  // Send the request and get the response
  auto http_response = http_client_inst->send_http_request(
      oai::common::sbi::method_e::POST, http_request);

  if (http_response.status_code ==
      oai::common::sbi::http_status_code::NO_RESPONSE) {
    Logger::amf_sbi().error(
        "HTTP request timeout (no response received) for Create SM Context "
        "(SUPI: %s, PDU Session ID: %d, URI: %s)",
        supi.c_str(), pdu_session_id, remote_uri.c_str());
    return false;
  }

  std::string json_data_response  = {};
  std::optional<std::string> n1sm = {};
  std::optional<std::string> n2sm = {};
  nlohmann::json response_data    = {};
  bstring n1sm_hex                = nullptr;
  bstring n2sm_hex                = nullptr;

  if (http_response.body.size() > 0) {
    if (!parser.parse(http_response.body)) {
      json_data_response = http_response.body;
    } else {
      parser.get(oai::utils::JSON_CONTENT_ID_MIME, json_data_response);
      parser.get(oai::utils::N1_SM_CONTENT_ID, n1sm);
      parser.get(oai::utils::N2_SM_CONTENT_ID, n2sm);
    }
  }

  Logger::amf_sbi().info("JSON part %s", json_data_response.c_str());

  if ((http_response.status_code != oai::common::sbi::http_status_code::OK) &&
      (http_response.status_code !=
       oai::common::sbi::http_status_code::CREATED) &&
      (http_response.status_code !=
       oai::common::sbi::http_status_code::NO_CONTENT)) {
    // ERROR
    if (http_response.body.size() < 1) {
      Logger::amf_sbi().error("There's no content in the response");
      return false;
    }
    // TODO: HO

    // Transfer N1 to gNB/UE if available
    if (n1sm.has_value()) {
      try {
        response_data = nlohmann::json::parse(json_data_response);
      } catch (nlohmann::json::exception& e) {
        Logger::amf_sbi().warn("Could not get JSON content from the response");
        // Set the default Cause
        response_data["error"]["cause"] = "504 Gateway Timeout";
      }

      Logger::amf_sbi().debug(
          "Get response with json_data: %s", json_data_response.c_str());
      amf_conv::msg_str_2_msg_hex(n1sm.value(), n1sm_hex);
      oai::utils::output_wrapper::print_buffer(
          "amf_sbi", "Get response with n1sm:", (uint8_t*) bdata(n1sm_hex),
          blength(n1sm_hex));

      std::string cause = response_data["error"]["cause"];
      Logger::amf_sbi().debug(
          "Network Function services failure (with cause %s)", cause.c_str());
      handle_post_sm_context_response_error(
          http_response.status_code, cause, n1sm_hex, supi, pdu_session_id);

      oai::utils::utils::bdestroy_wrapper(&n1sm_hex);
    }

  } else {  // Response with success code
            // Store location of the created context in case of PDU Session
            // Establishment
    if (auto loc_header = http_response.headers.find("location");
        loc_header != http_response.headers.end()) {
      Logger::amf_sbi().info(
          "Location of the created SMF context: %s",
          loc_header->second.c_str());
      psc->smf_info.context_location = loc_header->second;
      Logger::amf_sbi().debug(
          "Stored SMF context_location for PDU Session ID %d, SUPI %s: %s",
          pdu_session_id, supi.c_str(), psc->smf_info.context_location.c_str());
      Logger::amf_sbi().debug(
          "SMF info_available: %s, uri_root: %s",
          psc->smf_info.info_available ? "true" : "false",
          psc->smf_info.uri_root.c_str());
    }

    try {
      response_data = nlohmann::json::parse(json_data_response);
    } catch (nlohmann::json::exception& e) {
      Logger::amf_sbi().warn("Could not get JSON content from the response");
      // TODO:
      return false;
    }

    request_result                       = true;
    nlohmann::json process_response_data = {};

    bool is_ho_procedure              = false;
    bool is_up_deactivation_procedure = false;
    bool is_service_request           = false;

    // For N2 HO
    if (response_data.find("hoState") != response_data.end()) {
      is_ho_procedure = true;

      std::string ho_state = {};
      try {
        response_data.at("hoState").get_to(ho_state);
      } catch (nlohmann::json::exception& e) {
        Logger::amf_sbi().warn("Could not get HO state from the response");
      }

      if (boost::iequals(ho_state, "COMPLETED")) {
        if (response_data.find("pduSessionId") != response_data.end())
          process_response_data["pduSessionId"] =
              response_data.at("pduSessionId");
      } else if (n2sm.has_value()) {
        process_response_data["n2sm"] = n2sm.value();
      }
    }

    // UP deactivation
    if (response_data.find("upCnxState") != response_data.end()) {
      Logger::amf_sbi().debug("UP Deactivation");
      std::string up_cnx_state = {};

      try {
        response_data.at("upCnxState").get_to(up_cnx_state);
      } catch (nlohmann::json::exception& e) {
        Logger::amf_sbi().warn(
            "Could not get UP connection state from the response");
      }

      if (boost::iequals(up_cnx_state, "DEACTIVATED")) {
        is_up_deactivation_procedure = true;
        process_response_data[kSbiResponseHttpResponseCode] =
            http_response.status_code;
      }

      // Service Request
      if (boost::iequals(up_cnx_state, "ACTIVATING")) {
        is_service_request = true;
        process_response_data[kSbiResponseHttpResponseCode] =
            http_response.status_code;
        // Update PDU Session Context
        if (n2sm.has_value()) {
          amf_conv::msg_str_2_msg_hex(n2sm.value(), n2sm_hex);
          oai::utils::output_wrapper::print_buffer(
              "amf_sbi", "[Service Request] Get response N2 SM:",
              (uint8_t*) bdata(n2sm_hex), blength(n2sm_hex));
          psc->n2sm              = bstrcpy(n2sm_hex);
          psc->is_n2sm_available = true;
        }
      }
    }

    // Notify to the result
    if ((promise_id > 0) and (is_ho_procedure or is_up_deactivation_procedure or
                              is_service_request)) {
      amf_app_inst->trigger_process_response(promise_id, process_response_data);
      oai::utils::utils::bdestroy_wrapper(&n1sm_hex);
      oai::utils::utils::bdestroy_wrapper(&n2sm_hex);
      return request_result;
    }

    // Transfer N1/N2 to gNB/UE if available
    if (n1sm.has_value() or n2sm.has_value()) {
      auto itti_msg = std::make_shared<itti_n1n2_message_transfer_request>(
          TASK_AMF_SBI, TASK_AMF_APP);

      itti_msg->is_n1sm_set = false;
      itti_msg->is_n2sm_set = false;
      itti_msg->is_ppi_set  = false;

      if (n1sm.has_value() > 0) {
        amf_conv::msg_str_2_msg_hex(n1sm.value(), n1sm_hex);
        oai::utils::output_wrapper::print_buffer(
            "amf_sbi", "Get response N1 SM:", (uint8_t*) bdata(n1sm_hex),
            blength(n1sm_hex));
        itti_msg->n1sm        = bstrcpy(n1sm_hex);
        itti_msg->is_n1sm_set = true;
      }

      if (n2sm.has_value() > 0) {
        amf_conv::msg_str_2_msg_hex(n2sm.value(), n2sm_hex);
        oai::utils::output_wrapper::print_buffer(
            "amf_sbi", "Get response N2 SM:", (uint8_t*) bdata(n2sm_hex),
            blength(n2sm_hex));
        itti_msg->n2sm        = bstrcpy(n2sm_hex);
        itti_msg->is_n2sm_set = true;
        itti_msg->n2sm_info_type =
            response_data["n2SmInfoType"].get<std::string>();
      }

      itti_msg->supi           = supi;
      itti_msg->pdu_session_id = pdu_session_id;

      int ret = itti_inst->send_msg(itti_msg);
      if (0 != ret) {
        Logger::amf_sbi().error(
            "Could not send ITTI message %s to task TASK_AMF_APP",
            itti_msg->get_msg_name());
      }
    }

    oai::utils::utils::bdestroy_wrapper(&n1sm_hex);
    oai::utils::utils::bdestroy_wrapper(&n2sm_hex);
  }

  return request_result;
}

//------------------------------------------------------------------------------
bool amf_sbi::send_http_request(
    const std::string& remote_uri, std::string& json_data,
    std::string& n1sm_msg, std::string& n2sm_msg, uint8_t http_version,
    uint32_t& response_code, const uint32_t& promise_id) {
  uint8_t number_parts           = 0;
  oai::utils::mime_parser parser = {};
  std::string body               = {};
  bool is_multipart              = true;

  // prepare the body content
  create_multipart_content(json_data, n1sm_msg, n2sm_msg, is_multipart, body);

  Logger::amf_sbi().info("Send HTTP message to %s", remote_uri.c_str());
  Logger::amf_sbi().debug("Send HTTP message to NF with body %s", body.c_str());

  oai::http::request http_request =
      http_client_inst->prepare_multipart_request(remote_uri, body);
  // Send the request and get the response
  auto http_response = http_client_inst->send_http_request(
      oai::common::sbi::method_e::POST, http_request);

  if (http_response.status_code ==
      oai::common::sbi::http_status_code::NO_RESPONSE) {
    return false;
  }

  std::string json_data_response = {};
  std::string n1sm               = {};
  std::string n2sm               = {};
  nlohmann::json response_data   = {};

  // clear input
  n1sm_msg  = {};
  n2sm_msg  = {};
  json_data = {};

  Logger::amf_sbi().info(
      "Get response with HTTP code (%ld)", http_response.status_code);
  Logger::amf_sbi().info("Response body %s", http_response.body.c_str());

  if (http_response.status_code ==
      oai::common::sbi::http_status_code::NO_RESPONSE) {
    // TODO: should be removed
    Logger::amf_sbi().error(
        "Cannot get response when calling %s", remote_uri.c_str());
    return false;
  }

  if (http_response.body.size() > 0) {
    number_parts =
        parser.parse(http_response.body, json_data_response, n1sm, n2sm);
  }

  if (number_parts == 0) {
    json_data_response = http_response.body;
  }

  Logger::amf_sbi().info("JSON part %s", json_data_response.c_str());

  if ((http_response.status_code != oai::common::sbi::http_status_code::OK) &&
      (http_response.status_code !=
       oai::common::sbi::http_status_code::CREATED) &&
      (http_response.status_code !=
       oai::common::sbi::http_status_code::NO_CONTENT)) {
    // TODO:

  } else {  // Response with success code
    try {
      response_data = nlohmann::json::parse(json_data_response);
    } catch (nlohmann::json::exception& e) {
      Logger::amf_sbi().warn("Could not get JSON content from the response");
      // TODO:
      return false;
    }

    // Transfer N1/N2 to gNB/UE if available
    if (number_parts > 1) {
      if (n1sm.size() > 0) {
        n1sm_msg = n1sm;
      }
      if (n2sm.size() > 0) {
        n2sm_msg = n2sm;
      }
    }
  }
  return true;
}

//-----------------------------------------------------------------------------------------------------
bool amf_sbi::send_http_request(
    const std::string& remote_uri, const oai::common::sbi::method_e method,
    const std::string& msg_body, nlohmann::json& response_json,
    uint32_t& response_code, uint8_t http_version) {
  Logger::amf_sbi().info("Send HTTP message to %s", remote_uri.c_str());
  Logger::amf_sbi().info("HTTP message Body: %s", msg_body.c_str());

  oai::http::request http_request =
      http_client_inst->prepare_json_request(remote_uri, msg_body);

  if (!route_udm_request(http_request)) return false;
  // Send the request and get the response
  auto http_response =
      http_client_inst->send_http_request(method, http_request);

  if (http_response.status_code ==
      oai::common::sbi::http_status_code::NO_RESPONSE) {
    Logger::amf_sbi().info(
        "Cannot get response when calling %s", remote_uri.c_str());
    return false;
  }

  std::string response = http_response.body;
  bool is_response_ok  = true;
  response_code        = http_response.status_code;
  Logger::amf_sbi().info("Get response with HTTP code (%ld)", response_code);

  if ((http_response.status_code != oai::common::sbi::http_status_code::OK) and
      (http_response.status_code !=
       oai::common::sbi::http_status_code::CREATED) and
      (http_response.status_code !=
       oai::common::sbi::http_status_code::NO_CONTENT)) {
    is_response_ok = false;

    if (response.size() < 1) {
      Logger::amf_sbi().info("There's no content in the response");
      response_json = {};
      return false;
    }
  }

  try {
    response_json = nlohmann::json::parse(response);
  } catch (nlohmann::json::exception& e) {
    Logger::amf_sbi().info("Could not get JSON content from the response");
    response_json = {};
    return false;
  }
  return true;
}

//-----------------------------------------------------------------------------------------------------
bool amf_sbi::send_http_request(
    const std::string& remote_uri, const oai::common::sbi::method_e method,
    const std::string& msg_body, oai::http::response& http_response) {
  Logger::amf_sbi().info("Send HTTP message to %s", remote_uri.c_str());
  Logger::amf_sbi().info("HTTP message Body: %s", msg_body.c_str());

  oai::http::request http_request =
      http_client_inst->prepare_json_request(remote_uri, msg_body);

  if (!route_udm_request(http_request)) return false;
  // Send the request and get the response
  http_response = http_client_inst->send_http_request(method, http_request);

  if (http_response.status_code ==
      oai::common::sbi::http_status_code::NO_RESPONSE) {
    Logger::amf_sbi().warn(
        "Cannot get response when calling %s", remote_uri.c_str());
  }

  Logger::amf_sbi().info(
      "Get response with HTTP code: %ld", http_response.status_code);

  Logger::amf_sbi().debug("Get response with body\n, %s ", http_response.body);
  return true;
}

//------------------------------------------------------------------------------
bool amf_sbi::get_nrf_uri(
    const snssai_t& snssai, const plmn_t& plmn, const std::string& dnn,
    std::string& nrf_uri) {
  if (!amf_cfg->support_features.enable_nssf) {
    // Get NRF info from configuration file if available
    amf_sbi_helper::get_nrf_disc_search_nf_instances_uri(
        amf_cfg->nrf_addr, nrf_uri);
    return true;
  } else {  // Get NRF info from NSSF
    Logger::amf_sbi().debug(
        "Send NS Selection to NSSF to discover the appropriate NRF");
    bool result = false;

    nlohmann::json response_data = {};
    uint32_t response_code       = 0;

    auto dnn_opt = std::make_optional<std::string>(dnn);
    get_network_slice_information(
        snssai, plmn, dnn_opt, amf_app_inst->get_nf_instance(), response_data,
        response_code);

    if (response_code != oai::common::sbi::http_status_code::OK) {
      Logger::amf_sbi().warn("NS Selection, could not get response from NSSF");
      result = false;
    } else {
      // Process data to obtain NRF info
      if (response_data.find("nsiInformation") != response_data.end()) {
        if (response_data["nsiInformation"].count("nrfId") > 0) {
          // TODO: Should be remove when NSSF is updated with NRF Disc URI
          std::string nrf_id =
              response_data["nsiInformation"]["nrfId"].get<std::string>();
          std::vector<std::string> split_result;
          boost::split(split_result, nrf_id, boost::is_any_of("/"));
          if (split_result.size() > 4) {
            nrf_uri = split_result[2] + "/nnrf-disc/" + split_result[4] +
                      "/nf-instances";
          }
          Logger::amf_sbi().debug(
              "NS Selection, NRF's URI: %s", nrf_uri.c_str());
          result = true;
        }

        std::string nsi_id = {};
        if (response_data["nsiInformation"].count("nsi_id") > 0)
          nsi_id = response_data["nsiInformation"]["nsiId"].get<std::string>();
      }
    }

    return result;
  }
  return true;
}

//------------------------------------------------------------------------------
void amf_sbi::get_network_slice_information(
    const snssai_t& snssai, const plmn_t& plmn,
    const std::optional<std::string>& dnn, const std::string& amf_instance_id,
    nlohmann::json& response_data, uint32_t& response_code) {
  // Get NSI information from NSSF
  nlohmann::json slice_info  = {};
  nlohmann::json snssai_info = {};
  snssai_info["sst"]         = snssai.sst;
  if (!snssai.sd.empty()) snssai_info["sd"] = snssai.sd;
  slice_info["sNssai"]            = snssai_info;
  slice_info["roamingIndication"] = "NON_ROAMING";
  // ToDo Add TAI

  std::string nssf_uri =
      amf_sbi_helper::get_nssf_network_slice_selection_information_uri(
          amf_cfg->nssf_addr);

  std::string parameters = {};
  parameters.append("?nf-type=AMF&nf-id=")
      .append(url_encode(amf_instance_id))
      .append("&slice-info-request-for-pdu-session=")
      .append(url_encode(slice_info.dump()));
  nssf_uri += parameters;

  Logger::amf_sbi().debug(
      "Send Network Slice Information Retrieval, URI %s", nssf_uri.c_str());

  send_http_request(
      nssf_uri, oai::common::sbi::method_e::GET, "", response_data,
      response_code, amf_cfg->support_features.http_version);

  Logger::amf_sbi().debug(
      "NS Selection, response from NSSF, json data: \n %s",
      response_data.dump().c_str());
}

//------------------------------------------------------------------------------
void amf_sbi::handle_itti_message(itti_sbi_sdm_subscribe& itti_msg) {
  Logger::amf_sbi().debug(
      "Send Nudm_SDM_Subscribe towards UDM for SUPI %s", itti_msg.supi.c_str());

  // Construct the UDM SDM subscriptions endpoint URL
  // Pattern: {udm_uri_root}/nudm-sdm/{api_version}/{supi}/sdm-subscriptions
  std::string uri = amf_cfg->udm_addr.uri_root + amf_sbi_helper::UdmSdmBase +
                    amf_cfg->udm_addr.api_version + "/" + itti_msg.supi +
                    "/sdm-subscriptions";

  nlohmann::json json_body = {};
  to_json(json_body, itti_msg.sdm_sub);
  std::string body = json_body.dump();

  oai::http::response http_response = {};
  send_http_request(uri, oai::common::sbi::method_e::POST, body, http_response);

  if (http_response.status_code ==
      oai::common::sbi::http_status_code::CREATED) {
    // Extract the subscription ID from the Location header
    std::string subscription_id = {};
    if (auto loc_it = http_response.headers.find("location");
        loc_it != http_response.headers.end()) {
      subscription_id = loc_it->second;
      Logger::amf_sbi().info(
          "UDM SDM subscription created for SUPI %s, location: %s",
          itti_msg.supi.c_str(), subscription_id.c_str());
    }

    // Store the subscription ID in the UE context for later unsubscribe
    std::shared_ptr<ue_context> uc =
        amf_app_inst->get_ue_context(itti_msg.supi);
    if (uc) {
      uc->udm_sdm_subscription_id = subscription_id;
    }
  } else {
    Logger::amf_sbi().warn(
        "UDM SDM subscription failed for SUPI %s, HTTP status %u",
        itti_msg.supi.c_str(), http_response.status_code);
  }
}

//------------------------------------------------------------------------------
void amf_sbi::handle_itti_message(itti_sbi_sdm_unsubscribe& itti_msg) {
  Logger::amf_sbi().debug(
      "Send Nudm_SDM_Unsubscribe towards UDM for SUPI %s (subscription %s)",
      itti_msg.supi.c_str(), itti_msg.subscription_id.c_str());

  if (itti_msg.subscription_id.empty()) {
    Logger::amf_sbi().warn(
        "Empty subscription_id for SUPI %s — skipping unsubscribe",
        itti_msg.supi.c_str());
    return;
  }

  // The subscription_id is the full Location URI returned by UDM.
  // DELETE {subscription_id} (TS 29.503 §5.2.3.3.4)
  oai::http::response http_response = {};
  send_http_request(
      itti_msg.subscription_id, oai::common::sbi::method_e::DELETE, {},
      http_response);

  if (http_response.status_code ==
          oai::common::sbi::http_status_code::NO_CONTENT ||
      http_response.status_code == oai::common::sbi::http_status_code::OK) {
    Logger::amf_sbi().info(
        "UDM SDM unsubscription successful for SUPI %s", itti_msg.supi.c_str());
    // Clear the stored subscription ID
    std::shared_ptr<ue_context> uc =
        amf_app_inst->get_ue_context(itti_msg.supi);
    if (uc) uc->udm_sdm_subscription_id.clear();
  } else {
    Logger::amf_sbi().warn(
        "UDM SDM unsubscription failed for SUPI %s, HTTP status %u",
        itti_msg.supi.c_str(), http_response.status_code);
  }
}

//------------------------------------------------------------------------------
void amf_sbi::create_multipart_content(
    const std::string& json_data, const std::string& n1sm_msg,
    const std::string& n2sm_msg, bool is_multipart, std::string& body) {
  oai::utils::mime_parser parser = {};
  is_multipart                   = true;

  if ((n1sm_msg.size() > 0) and (n2sm_msg.size() > 0)) {
    parser.create_multipart_related_content(
        body, json_data, oai::http::MIME_BOUNDARY, n1sm_msg, n2sm_msg);
  } else if (n1sm_msg.size() > 0) {  // only N1 content
    parser.create_multipart_related_content(
        body, json_data, oai::http::MIME_BOUNDARY, n1sm_msg,
        oai::utils::multipart_related_content_part_e::NAS);
  } else if (n2sm_msg.size() > 0) {  // only N2 content
    parser.create_multipart_related_content(
        body, json_data, oai::http::MIME_BOUNDARY, n2sm_msg,
        oai::utils::multipart_related_content_part_e::NGAP);
  } else {
    body         = json_data;
    is_multipart = false;
  }
}
