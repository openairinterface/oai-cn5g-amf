/*
 * SPDX-License-Identifier: LicenseRef-CSSL-1.0
 */

#ifndef _AMF_N1_H_
#define _AMF_N1_H_

#include <map>
#include <shared_mutex>

#include "3gpp_24.501.hpp"
#include "3gpp_29.503.h"
#include "AuthorizedNetworkSliceInfo.h"
#include "Nssai.h"
#include "RegistrationAccept.hpp"
#include "SliceInfoForRegistration.h"
#include "amf.hpp"
#include "amf_event.hpp"
#include "amf_statistics.hpp"
#include "bstrlib.h"
#include "itti.hpp"
#include "itti_msg_n1.hpp"
#include "nas_context.hpp"
#include "nas_procedure_manager.hpp"
#include "nas_state_machine.hpp"
#include "nas_timer_manager.hpp"
#include "pdu_session_context.hpp"
#include "ue_context.hpp"

namespace amf_application {

/*
 * NAS integrity (MAC) verification
 *   - verified          : the MAC was computed and matches
 *   - no_integrity_ia0  : the selected integrity algorithm is the null
 *                         algorithm 5G-IA0. Only acceptable under the
 *                         unauthenticated-emergency exception (TS 33.501
 *                         §5.5.2); otherwise the message MUST be dropped.
 *   - error             : unsupported algorithm or invalid input. The message
 *                         MUST be dropped (never processed).
 */
enum class nas_integrity_result { verified, no_integrity_ia0, error };

class amf_n1 {
 public:
  amf_n1();
  virtual ~amf_n1();

  /*
   * Handle ITTI message
   * @param [itti_uplink_nas_data_ind&]: ITTI message
   * @return void
   */
  void handle_itti_message(itti_uplink_nas_data_ind&);

  /*
   * Handle ITTI message
   * @param [itti_downlink_nas_transfer&]: ITTI message
   * @return void
   */
  void handle_itti_message(itti_downlink_nas_transfer& itti_msg);

  /*
   * Handle NAS Establishment Request (Registration Request, Service Request)
   * @param [uint8_t] security_header_type: Security Header Type
   * @param [std::shared_ptr<nas_context>] nc: Shared pointer to the NAS context
   * @param [uint32_t] ran_ue_ngap_id: RAN UE NGAP Id
   * @param [uint64_t] amf_ue_ngap_id: AMF UE NGAP Id
   * @param [bstring] plain_msg: NAS message in plain text
   * @param [std::string] snn: Serving Network
   * @param [uint8_t] ulCount: UL Sequence number
   * @param [bool] integrity_verified: true only when this message was received
   * security-protected AND verify_and_decipher_uplink_nas() returned true for
   * it. It is false for a plaintext message and for a protected message whose
   * MAC check failed but whose inner type is on the TS 24.501 section 4.4.4.3
   * cleartext allow-list and was therefore re-admitted. security_header_type
   * is NOT a substitute: it stays non-plain on that re-admission path.
   * @return void
   */
  void nas_signalling_establishment_request_handle(
      uint8_t security_header_type, std::shared_ptr<nas_context> nc,
      uint32_t ran_ue_ngap_id, uint64_t amf_ue_ngap_id, bstring plain_msg,
      std::string snn, uint32_t ulCount, bool integrity_verified);

  /*
   * Handle UL NAS message (Authentication Response, Security Mode Complete,
   * etc)
   * @param [const uint32_t] ran_ue_ngap_id: RAN UE NGAP Id
   * @param [const uint64_t] amf_ue_ngap_id: AMF UE NGAP Id
   * @param [bstring] plain_msg: NAS message in plain text
   * @param [uint8_t] security_header_type: Security header type
   * @param [const plmn_t&] plmn: PLMN
   * @return void
   */
  void uplink_nas_msg_handle(
      const uint32_t ran_ue_ngap_id, const uint64_t amf_ue_ngap_id,
      bstring plain_msg, uint8_t security_header_type, const plmn_t& plmn);

  /*
   * Get Security Header Type (2 bytes) from NAS message
   * @param [uint8_t&] type: Security Header Type
   * @param [uint8_t*] buffer: NAS message
   * @param [uint32_t] length: Length of NAS message
   * @return true if can decode with an appropriate Security Header Type,
   * otherwise return false
   */
  bool check_security_header_type(
      uint8_t& type, const uint8_t* buffer, const uint32_t length);

  /*
   * Get UE NAS context associated with a GUTI if the context exists and is not
   * null
   * @param [const std::string&] guti: UE GUTI
   * @param [std::shared_ptr<nas_context>&] nc: Retrieved UE NAS Context
   * @return true if the context exists and is not null, otherwise return false
   */
  bool guti_2_nas_context(
      const std::string& guti, std::shared_ptr<nas_context>& nc) const;

  /*
   * Store an UE NAS context associated with a GUTI
   * @param [const std::string&] guti: UE GUTI
   * @param [const std::shared_ptr<nas_context>&] nc: pointer to UE NAS context
   * @return void
   */
  void set_guti_2_nas_context(
      const std::string& guti, const std::shared_ptr<nas_context>& nc);

  /*
   * Remove UE NAS context associated with a GUTI, if still bound to owner
   * @param [const std::string&] guti: UE GUTI
   * @param [const std::shared_ptr<ue_context>&] owner: expected UE context
   * @return true if successful, otherwise return false
   */
  bool remove_guti_2_nas_context(
      const std::string& guti, const std::shared_ptr<ue_context>& owner);

  /*
   * Verify if a UE NAS context associated with an AMF UE NGAP ID exists and is
   * not null
   * @param [const uint64_t& ] amf_ue_ngap_id: AMF UE NGAP ID
   * @param [std::shared_ptr<nas_context>&] nc: pointer to UE NAS context
   * @return true if the UE NAS context exists (and not null), otherwise false
   */
  bool get_nas_ctx_by_amf_ue_id(
      const uint64_t& amf_ue_ngap_id, std::shared_ptr<nas_context>& nc) const;

  /*
   * Store an UE NAS context associated with an AMF UE NGAP ID
   * @param [const uint64_t& ] amf_ue_ngap_id: AMF UE NGAP ID
   * @param [const std::shared_ptr<nas_context>&] nc: pointer to UE NAS context
   * @return void
   */
  void set_amf_ue_ngap_id_2_nas_context(
      const uint64_t& amf_ue_ngap_id, std::shared_ptr<nas_context> nc);

  /*
   * Remove UE NAS context associated with an AMF UE NGAP ID
   * @param [const uint64_t& ] amf_ue_ngap_id: AMF UE NGAP ID
   * @return true if successful, otherwise return false
   */
  bool remove_amf_ue_ngap_id_2_nas_context(const uint64_t& amf_ue_ngap_id);

  /*
   * Get UE NAS context associated with an SUPI
   * @param [const std::string&] imsi: UE SUPI
   * @param [const std::shared_ptr<nas_context>&] nc: pointer to UE NAS context
   * @return true if the NAS context exists and is not null, otherwise return
   * false
   */
  bool supi_2_nas_context(
      const std::string& imsi, std::shared_ptr<nas_context>&) const;

  /*
   * Get the UE Connection Management (CM) state for a SUPI [TS 23.501 §5.3.2]
   * @param [const std::string&] supi: UE SUPI
   * @return CM_CONNECTED or CM_IDLE (defaults to CM_CONNECTED if no context)
   */
  cm_state_t get_ue_cm_state(const std::string& supi);

  /*
   * Store an UE NAS context associated with an SUPI
   * @param [const std::string&] imsi: UE SUPI
   * @param [const std::shared_ptr<nas_context>&] nc: pointer to UE NAS context
   * @return void
   */
  void set_supi_2_nas_context(
      const std::string& imsi, const std::shared_ptr<nas_context>& nc);

  /*
   * Remove UE NAS context associated with an IMSI, if still bound to owner
   * @param [const std::string&] imsi: UE IMSI
   * @param [const std::shared_ptr<ue_context>&] owner: expected UE context
   * @return true if successful, otherwise return false
   */
  bool remove_supi_2_nas_context(
      const std::string& imsi, const std::shared_ptr<ue_context>& owner);

  /*
   * Perform Registration procedure
   * @param [std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS Context
   * @param [uint8_t&] cause: 5GMM cause when Registration Request
   * procedure not accepted by the network
   * @return true if accepted by the network, otherwise return false
   */
  bool run_registration_procedure(
      std::shared_ptr<nas_context>& nc, uint8_t& cause);

  /*
   * Perform Mobility Registration procedure
   * @param [std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS Context
   * @param [const std::optional<uint16_t>&] uplink_data_status_opt: UL Data
   * Status
   * @param [const std::optional<uint16_t>&] pdu_session_status_opt: PDU Session
   * Status
   * @param [uint8_t&] cause: 5GMM cause when Registration Request
   * procedure not accepted by the network
   * @return true if accepted by the network, otherwise return false
   */
  bool run_mobility_registration_update_procedure(
      std::shared_ptr<nas_context>& nc,
      const std::optional<uint16_t>& uplink_data_status_opt,
      const std::optional<uint16_t>& pdu_session_status_opt, uint8_t& cause);

  /*
   * Perform Periodic Registration Update procedure
   * @param [std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS Context
   * @param [const std::optional<uint16_t>&] pdu_session_status_opt: PDU Session
   * Status
   * @param [uint8_t&] cause: 5GMM cause when Registration Request
   * procedure not accepted by the network
   * @return true if success, otherwise return false
   */
  bool run_periodic_registration_update_procedure(
      std::shared_ptr<nas_context>& nc,
      const std::optional<uint16_t>& pdu_session_status_opt, uint8_t& cause);

  /*
   * Perform Periodic Registration Update procedure
   * @param [std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS Context
   * @param [bstring&] nas_msg: NAS message
   * @param [uint8_t&] cause: 5GMM cause when Registration Request
   * procedure not accepted by the network
   * @return true if success, otherwise return false
   */
  bool run_periodic_registration_update_procedure(
      std::shared_ptr<nas_context>& nc, bstring& nas_msg, uint8_t& cause);

  /*
   * Generate the Authentication Vectors (either from AUSF(UDM) or generate
   * locally in AMF)
   * @param [std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS Context
   * @return true if generated successfully, otherwise return false
   */
  bool auth_vectors_generator(std::shared_ptr<nas_context>& nc);

  /*
   * Get the Authentication Vectors from an external AUSF
   * @param [std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS Context
   * @return true if generated successfully, otherwise return false
   */
  bool get_authentication_vectors_from_ausf(std::shared_ptr<nas_context>& nc);

  /*
   * Get the 5G AKA Confirmation from an external AUSF
   * @param [std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS Context
   * @param [bstring] resStar: resStar
   * @return true if generated successfully, otherwise return false
   */
  bool _5g_aka_confirmation_from_ausf(
      std::shared_ptr<nas_context>& nc, bstring resStar);

  /*
   * Handle the Authentication Vector to setup security context with the UE
   * @param [std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS Context
   * @param [uint8_t&] cause: 5GMM cause
   * @return true if successful, otherwise, false
   */
  bool handle_auth_vector_successful_result(
      std::shared_ptr<nas_context>& nc, uint8_t& cause);

  /*
   * Start the Identification procedure
   * @param [std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS Context
   * @param [uint8_t&] cause: 5GMM cause when Identification Request
   * cannot be processed by the network
   * @return true if successful, otherwise, false
   */
  bool start_identification_procedure(
      std::shared_ptr<nas_context>& nc, uint8_t& cause);

  /*
   * Start the Authenticatio procedure
   * @param [std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS Context
   * @param [int] vindex: vindex
   * @param [uint8_t] ngksi: ngksi
   * @param [uint8_t&] cause: 5GMM cause when Authentication Request
   * cannot be processed by the network
   * @return true if successful, otherwise, false
   */
  bool start_authentication_procedure(
      std::shared_ptr<nas_context>& nc, int vindex, uint8_t ngksi,
      uint8_t& cause);

  /*
   * Perform the Security Mode Control procedure
   * @param [std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS Context
   * @param [uint8_t&] cause: 5GMM cause when Security Mode Control
   * cannot be processed by the network
   * @return true if successful, otherwise return false
   */
  bool start_security_mode_control_procedure(
      std::shared_ptr<nas_context>& nc, uint8_t& cause);

  /*
   * Verify whether a common nas procedure is running
   * @param [std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS Context
   * @return true if yes, otherwise return false
   */
  bool check_nas_common_procedure_on_going(std::shared_ptr<nas_context>& nc);

  /*
   * Select the appropriate Security Algorithms for the UE
   * @param [uint8_t] nea: supported NEA (UE)
   * @param [uint8_t] nia: supported NIA (UE)
   * @param [uint8_t&] amf_nea: selected NEA
   * @param [uint8_t&] amf_nia: selected NIA
   * @return true if can find appropriate NEA, NIA
   */
  bool security_select_algorithms(
      uint8_t nea, uint8_t nia, uint8_t& amf_nea, uint8_t& amf_nia);

  /*
   * Encode the NAS message with corresponding integrity and ciphered algorithms
   * @param [nas_secu_ctx&] nsc: NAS Security context
   * @param [bool] is_secu_ctx_new: indicate the status of the security context
   * (new/old)
   * @param [uint8_t] security_header_type: Security Header Type
   * @param [uint8_t] direction: Direction
   * @param [uint8_t*] input_nas_buf: Buffer of the input NAS
   * @param [int] input_nas_les: Length of the buffer
   * @param [bstring&] encrypted_nas: Encrypted NAS (output)
   * @return void
   */
  void encode_nas_message_protected(
      nas_secu_ctx& nsc, bool is_secu_ctx_new, uint8_t security_header_type,
      uint8_t direction, uint8_t* input_nas_buf, int input_nas_len,
      bstring& encrypted_nas);

  /*
   * Encrypt with integrity algorithm
   * @param [nas_secu_ctx&] nsc: NAS Security context
   * @param [uint8_t] direction: Direction
   * @param [uint8_t*] input_nas_buf: Buffer of the input NAS
   * @param [int] input_nas_les: Length of the buffer
   * @param [uint32_t&] mac: calculated MAC (result for NIA)
   * @return true if MAC can be calculated successfully, otherwise return false
   */
  nas_integrity_result nas_message_integrity_protected(
      nas_secu_ctx& nsc, uint8_t direction, uint32_t count, uint8_t* input_nas,
      int input_nas_len, uint32_t& mac);

  /*
   * Verify (and, when ciphered, decipher) an uplink security-protected NAS
   * message.
   * @param [std::shared_ptr<nas_context>&] nc: UE NAS context
   * @param [bstring] received_nas_msg: full received security-protected NAS PDU
   * @param [bool] is_ciphered: whether the security header type is a ciphered
   * type (0x2 / 0x4)
   * @param [bstring&] decoded_plain_msg: output plain NAS message
   * @param [uint32_t&] estimated_count: output full 24-bit estimated uplink
   * COUNT that was accepted
   * @return true if the message is authentic and accepted, false if it must be
   * dropped
   */
  bool verify_and_decipher_uplink_nas(
      std::shared_ptr<nas_context>& nc, bstring received_nas_msg,
      bool is_ciphered, bstring& decoded_plain_msg, uint32_t& estimated_count);

  /*
   * Check whether a plaintext (non-integrity-protected) NAS message type is on
   * the AMF plaintext allow-list of TS 24.501 §4.4.4.3.
   * @param [uint8_t] message_type: 5GMM message type
   * @return true if the message may be accepted unprotected
   */
  bool is_plaintext_message_allowed(uint8_t message_type);

  /*
   * Cipher NAS message with the corresponding ciphered algorithm
   * @param [nas_secu_ctx&] nsc: NAS Security context
   * @param [uint8_t] direction: Direction
   * @param [bstring] input_nas: Input NAS message
   * @param [bstring&] output_nas: Output NAS message
   * @return true if message is successfully ciphered, otherwise return false
   */
  bool nas_message_cipher_protected(
      nas_secu_ctx& nsc, uint8_t direction, bstring input_nas,
      bstring& output_nas);

  /*
   * Decipher the value of the NAS message container IE of an initial NAS
   * message
   * @param [nas_secu_ctx&] nsc: NAS Security context
   * @param [bstring] container: Value of the NAS message container IE
   * @param [bstring&] plain_msg: Deciphered NAS message
   * @return true if the value is successfully deciphered, otherwise false
   */
  bool decipher_nas_message_container(
      nas_secu_ctx& nsc, bstring container, bstring& plain_msg);

  /*
   * Get the list of PDU session to be activated from PDU session status
   * @param [uint16_t] status: PDU Session Status/Uplink Data Status
   * @param [std::vector<uint8_t>&] pdu_session_to_be_activated: list of PDU
   * session to be activated
   * @return void
   */
  void get_pdu_session_to_be_activated(
      const uint16_t status, std::vector<uint8_t>& pdu_session_to_be_activated);

  /*
   * Initialize Registration Accept with the parameters from NAS context
   * @param [std::unique_ptr<oai::nas::RegistrationAccept>&]
   * registration_accept: Pointer to the Registration Accept message
   * @param [std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS Context
   * @return void
   */
  void initialize_registration_accept(
      std::unique_ptr<oai::nas::RegistrationAccept>& registration_accept,
      const std::shared_ptr<nas_context>& nc);

  // Timers handling related functions
  /*
   * Handle the UE Reachable Timer timeout
   * @param [timer_id_t] timer_id: Timer ID
   * @param [std::string] amf_ue_ngap_id_str: string representation of AMF UE
   * NGAP ID
   * @return void
   */
  void mobile_reachable_timer_timeout(
      timer_id_t& timer_id, std::string amf_ue_ngap_id_str);

  /*
   * Set the status of timer timeout in the UE NAS context
   * @param [std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS Context
   * @param [const bool&] b: whether timer expires or not
   * @return void
   */
  void set_mobile_reachable_timer_timeout(
      std::shared_ptr<nas_context>& nc, const bool& b);

  /*
   * Get the status of timer timeout in the UE NAS context
   * @param [const std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS
   * Context
   * @param [bool&] b: timer timeout status
   * @return void
   */
  void get_mobile_reachable_timer_timeout(
      const std::shared_ptr<nas_context>& nc, bool& b) const;

  /*
   * Get the status of timer timeout in the UE NAS context
   * @param [const std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS
   * Context
   * @return bool, true if timer expires, otherwise, return false
   */
  bool get_mobile_reachable_timer_timeout(
      const std::shared_ptr<nas_context>& nc) const;

  /*
   * Store the UE Reachable Timer on the NAS context
   * @param [std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS Context
   * @param [const timer_id_t&] timer_id: Timer ID
   * @return void
   */
  void set_mobile_reachable_timer(
      std::shared_ptr<nas_context>& nc, const timer_id_t& t);

  /*
   * Store the Implicit Deregistration Timer on the NAS context
   * @param [std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS Context
   * @param [const timer_id_t&] timer_id: Timer ID
   * @return void
   */
  void set_implicit_deregistration_timer(
      std::shared_ptr<nas_context>& nc, const timer_id_t& t);

  /*
   * Stop the Mobile Reachable and Implicit Deregistration Timers (TS 24.501
   * 5.3.7: stopped when a NAS signalling connection is established), forget
   * their IDs so a late expiry is ignored, and allow paging again
   * @param [std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS Context
   * @return void
   */
  void stop_mobile_reachable_timers(std::shared_ptr<nas_context>& nc);

  /*
   * Handle the Implicit Deregistration Timer timeout
   * @param [timer_id_t] timer_id: Timer ID
   * @param [std::string] amf_ue_ngap_id_str: string representation of AMF UE
   * NGAP ID
   * @return void
   */
  void implicit_deregistration_timer_timeout(
      timer_id_t timer_id, std::string amf_ue_ngap_id_str);

  // NAS procedure timer expiry handlers
  void handle_t3550_expiry(timer_id_t timer_id, std::string amf_ue_ngap_id_str);
  void handle_t3560_expiry(timer_id_t timer_id, std::string amf_ue_ngap_id_str);
  void handle_t3570_expiry(timer_id_t timer_id, std::string amf_ue_ngap_id_str);
  void handle_t3522_expiry(timer_id_t timer_id, std::string amf_ue_ngap_id_str);
  void handle_t3555_expiry(timer_id_t timer_id, std::string amf_ue_ngap_id_str);
  void handle_t3513_expiry(timer_id_t timer_id, std::string amf_ue_ngap_id_str);
  void handle_t3565_expiry(timer_id_t timer_id, std::string amf_ue_ngap_id_str);

  // NETWORK SLICING RELATED FUNCTIONS

  /*
   * Reroute the Registration Request message to the target AMF if neccessary
   * @param [std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS Context
   * @param [bool&] reroute_result: true if reroute successfully
   * @return true if current AMF can't handle this request
   */
  bool reroute_registration_request(
      std::shared_ptr<nas_context>& nc, bool& reroute_result);

  /*
   * Get the Slice Selection Subscription Data (from UDM/configuration file)
   * @param [std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS Context
   * @param [oai::_3gpp::model::Nssai&] nssai: NSSAI
   * @return true if can get NSSAI from UDM/configuration file
   */
  bool get_slice_selection_subscription_data(
      const std::shared_ptr<nas_context>& nc, oai::_3gpp::model::Nssai& nssai);

  /*
   * Get the Slice Selection Subscription Data from the configuration file
   * @param [std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS Context
   * @param [oai::_3gpp::model::Nssai&] nssai: NSSAI
   * @return true if can get NSSAI from the configuration file
   */
  bool get_slice_selection_subscription_data_from_conf_file(
      const std::shared_ptr<nas_context>& nc, oai::_3gpp::model::Nssai& nssai);

  /*
   * Verify whether the current AMF can process the Subscribed NSSAIs or not
   * @param [const std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS
   * Context
   * @param [oai::_3gpp::model::Nssai&] nssai: NSSAI
   * @return true if AMF can process, otherwise return false
   */
  bool check_subscribed_nssai(
      const std::shared_ptr<nas_context>& nc, oai::_3gpp::model::Nssai& nssai);

  /*
   * Verify whether the current AMF can process the Requested NSSAIs or not
   * @param [const std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS
   * Context
   * @param [oai::_3gpp::model::Nssai&] nssai: NSSAI
   * @return true if AMF can process, otherwise return false
   */
  bool check_requested_nssai(const std::shared_ptr<nas_context>& nc);

  /*
   * Get the Network Selection Data (from NSSF/configuration file)
   * @param [const std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS
   * Context
   * @param [const std::string&] nf_instance_id: NF instance ID
   * @param [const oai::_3gpp::model::SliceInfoForRegistration&] slice_info:
   * Slice information
   * @param [oai::_3gpp::model::AuthorizedNetworkSliceInfo&]
   * authorized_network_slice_info: Authorized NSSAI
   * @return true if can get Network Selection Data from NSSF/configuration file
   */
  bool get_network_slice_selection(
      const std::shared_ptr<nas_context>& nc, const std::string& nf_instance_id,
      const oai::_3gpp::model::SliceInfoForRegistration& slice_info,
      oai::_3gpp::model::AuthorizedNetworkSliceInfo&
          authorized_network_slice_info);

  /*
   * Get the Network Selection Data from the configuration file
   * @param [const std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS
   * Context
   * @param [const std::string&] nf_instance_id: NF instance ID
   * @param [const oai::_3gpp::model::SliceInfoForRegistration&] slice_info:
   * Slice information
   * @param [oai::_3gpp::model::AuthorizedNetworkSliceInfo&]
   * authorized_network_slice_info: Authorized Network Slice Info
   * @return true if can get Network Selection Data from the configuration file
   */
  bool get_network_slice_selection_from_conf_file(
      const std::string& nf_instance_id,
      const oai::_3gpp::model::SliceInfoForRegistration& slice_info,
      oai::_3gpp::model::AuthorizedNetworkSliceInfo&
          authorized_network_slice_info) const;

  /*
   * Find the appropriate target AMF from the Authorized Network Slice
   * information (from NSSF/Conf file)
   * @param [const std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS
   * Context
   * @param [oai::_3gpp::model::AuthorizedNetworkSliceInfo&]
   * authorized_network_slice_info: Authorized NSSAI
   * @return true if can get the Target AMF info, otherwise return false
   */
  bool get_target_amf(
      const std::shared_ptr<nas_context>& nc, std::string& target_amf,
      const oai::_3gpp::model::AuthorizedNetworkSliceInfo&
          authorized_network_slice_info);

  /*
   * Select the target AMF from the list of candidates
   * @param [const std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS
   * Context
   * @param [std::string&] target_amf: Target AMF's URI
   * @param [const nlohmann::json&] amf_candidate_list: List of candidate AMFs
   * @return true if can select the appropriate target AMF, otherwise return
   * false
   */
  bool select_target_amf(
      const std::shared_ptr<nas_context>& nc, std::string& target_amf,
      const nlohmann::json& amf_candidate_list);

  /*
   * Send N1 message to the target AMF using N1 Message Notify API
   * @param [const std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS
   * Context
   * @param [const std::string&] target_amf: Target AMF's URI
   * @return void
   */
  void send_n1_message_notity(
      const std::shared_ptr<nas_context>& nc,
      const std::string& target_amf) const;

  /*
   * Reroute the Registration Request message to the target AMF via AN
   * @param [std::shared_ptr<nas_context>&] nc: Pointer to the UE NAS Context
   * @param [const std::string&] target_amf_set: Target AMF Set
   * @return true if the current AMF can forward Reroute NAS to AN successfully
   */
  bool reroute_nas_via_an(
      const std::shared_ptr<nas_context>& nc,
      const std::string& target_amf_set);

  /*
   * Get the target AMF Set ID info from the Target AMF Set info
   * @param [const std::string&] target_amf_set: Target AMF Set
   * @param [uint16_t&] amf_set_id: Target AMF Set ID
   * @return true if found, otherwise false
   */
  bool get_amf_set_id(const std::string& target_amf_set, uint16_t& amf_set_id);

  /*
   * Update the 5G CM state
   * @param [std::shared_ptr<nas_context>&] nc: Pointer to the NAS context
   * @param [const cm_state_t&] state: 5G CM state
   * @return void
   */
  void set_5gcm_state(
      std::shared_ptr<nas_context>& nc, const cm_state_t& state);

  /*
   * Get the 5G CM state
   * @param [const std::shared_ptr<nas_context>&] nc: Pointer to the NAS context
   * @param [cm_state_t&] state: 5G CM state
   * @return void
   */
  void get_5gcm_state(
      const std::shared_ptr<nas_context>& nc, cm_state_t& state) const;

  /*
   * Handle a NAS 5GMM state machine event and drive the state transition.
   * Does NOT acquire m_nas_context — caller must hold the lock if needed.
   * On success, updates statistics and triggers event subscription
   * notifications.
   * @param [std::shared_ptr<nas_context>&] nc: NAS context
   * @param [oai::amf::nas::nas_event_e] event: The NAS event
   * @return transition_result_t
   */
  oai::amf::nas::transition_result_t handle_nas_event(
      std::shared_ptr<nas_context>& nc, oai::amf::nas::nas_event_e event);

  /*
   * Check nas event transition possibility without state change
   * @param [uint64_t] amf_ue_ngap_id: AMF UE NGAP Id
   * @param [oai::amf::nas::nas_event_e] event: The NAS event
   * @return true if the transition is possible, otherwise return false
   */
  bool check_nas_event(
      const uint64_t amf_ue_ngap_id, oai::amf::nas::nas_event_e event);

  // Event Exposure-related functions
  /*
   * Handle the UE Location Change event to trigger the notification to the
   * subscribed NFs
   * @param [std::string] supi: SUPI
   * @param [oai::_3gpp::model::UserLocation] user_location: User location
   * information
   * @return void
   */
  void handle_ue_location_change(
      std::string supi, oai::_3gpp::model::UserLocation);

  /*
   * Handle the UE Reachability Status Change event to trigger the notification
   * to the subscribed NFs
   * @param [std::string] supi: SUPI
   * @param [uint8_t] status: Reachability status
   * @return void
   */
  void handle_ue_reachability_status_change(std::string supi, uint8_t status);

  /*
   * Handle the UE Registration Status Change event to trigger the notification
   * to the subscribed NFs
   * @param [std::string] supi: SUPI
   * @param [uint8_t] status: Registration status
   * @param [uint32_t] ran_ue_ngap_id: RAN UE NGAP ID
   * @param [uint64_t] amf_ue_ngap_id: AMF UE NGAP ID
   * @return void
   */
  void handle_ue_registration_state_change(
      std::string supi, uint8_t status, uint32_t ran_ue_ngap_id,
      uint64_t amf_ue_ngap_id);

  /*
   * Handle the UE Connectivity State Change event to trigger the notification
   * to the subscribed NFs
   * @param [std::string] supi: SUPI
   * @param [uint8_t] status: UE Connectivity status
   * @return void
   */
  void handle_ue_connectivity_state_change(std::string supi, uint8_t status);

  /*
   * Handle the UE Loss of Connectivity Change event to trigger the notification
   * to the subscribed NFs
   * @param [std::string] supi: SUPI
   * @param [uint8_t] status: UE Loss of Connectivity status
   * @param [uint32_t] ran_ue_ngap_id: RAN UE NGAP ID
   * @param [uint64_t] amf_ue_ngap_id: AMF UE NGAP ID
   * @return void
   */
  void handle_ue_loss_of_connectivity_change(
      std::string supi, uint8_t status, uint32_t ran_ue_ngap_id,
      uint64_t amf_ue_ngap_id);

  /*
   * Handle the UE Communication Failure event to trigger the notification to
   * the subscribed NFs
   * @param [std::string] supi: SUPI
   * @param [oai::_3gpp::model::CommunicationFailure] comm_failure:
   * Communication Failure reason
   * @return void
   */
  void handle_ue_communication_failure_change(
      std::string supi, oai::_3gpp::model::CommunicationFailure);

  /*
   * Trigger the UE Location Report notification to the subscribed NFs
   * @param [uint32_t] ran_ue_ngap_id: RAN UE NGAP ID
   * @param [const uint64_t] amf_ue_ngap_id: AMF UE NGAP ID
   * @return void
   */
  void trigger_ue_location_report(
      const uint32_t ran_ue_ngap_id, const uint64_t amf_ue_ngap_id);

  /*
   * Handle UE-initiated Deregistration Request message
   * @param [const uint32_t] ran_ue_ngap_id: RAN UE NGAP ID
   * @param [const uint64_t] amf_ue_ngap_id: AMF UE NGAP ID
   * @param [bstring] nas: NAS message
   * @return true if accepted by the network, otherwise return false
   */
  bool ue_initiate_de_registration_handle(
      const uint32_t ran_ue_ngap_id, const uint64_t amf_ue_ngap_id, bstring nas,
      uint8_t& cause);

  /*
   * Handle Registration Request message
   * @param [std::shared_ptr<nas_context>&] nc: Pointer to the NAS context
   * @param [const uint32_t] ran_ue_ngap_id: RAN UE NGAP ID
   * @param [const uint64_t] amf_ue_ngap_id: AMF UE NGAP ID
   * @param [const std::string&] snn: Serving Network
   * @param [bstring] reg: NAS Registration Request message
   * @param [bool] is_nas_message_container_ciphered: true if the NAS message
   * container IE, when present, is ciphered with the UE's current NAS security
   * context (initial NAS message, TS 24.501 section 4.4.6)
   * @param [uint8_t&] cause: 5GMM cause when Registration Request
   * procedure not accepted by the network
   * @return true if accepted by the network, otherwise return false
   */
  bool registration_request_handle(
      std::shared_ptr<nas_context>& nc, const uint32_t ran_ue_ngap_id,
      const uint64_t amf_ue_ngap_id, const std::string& snn, bstring reg,
      bool is_nas_message_container_ciphered, uint8_t& cause);

  /*
   * Handle Authentication Response message
   * @param [const uint32_t] ran_ue_ngap_id: RAN UE NGAP ID
   * @param [const uint64_t] amf_ue_ngap_id: AMF UE NGAP ID
   * @param [bstring] plain_msg: NAS Authentication Response message
   * @param [uint8_t] security_header_type: Security Header Type
   * @param [uint8_t&] cause: 5GMM cause when Authentication Response
   * procedure not accepted by the network
   * @return true if accepted by the network, otherwise return false
   */
  bool authentication_response_handle(
      const uint32_t ran_ue_ngap_id, const uint64_t amf_ue_ngap_id,
      bstring plain_msg, uint8_t security_header_type, uint8_t& cause);

  /*
   * Handle Authentication Failure message
   * @param [const uint32_t] ran_ue_ngap_id: RAN UE NGAP ID
   * @param [const uint64_t] amf_ue_ngap_id: AMF UE NGAP ID
   * @param [bstring] plain_msg: NAS Authentication Failure message
   * @param [uint8_t&] cause: 5GMM cause when Authentication Failure
   * procedure not accepted by the network
   * @return true if accepted by the network, otherwise return false
   */
  bool authentication_failure_handle(
      const uint32_t ran_ue_ngap_id, const uint64_t amf_ue_ngap_id,
      bstring plain_msg, uint8_t& cause);

  /*
   * Handle Security Mode Complete message
   * @param [const uint32_t] ran_ue_ngap_id: RAN UE NGAP ID
   * @param [const uint64_t] amf_ue_ngap_id: AMF UE NGAP ID
   * @param [bstring] nas_msg: NAS Security Mode Complete message
   * @param [uint8_t] security_header_type: Security Header Type
   * @param [uint8_t&] cause: 5GMM cause when Security Mode Complete
   * procedure not accepted by the network
   * @return true if accepted by the network, otherwise return false
   */
  bool security_mode_complete_handle(
      const uint32_t ran_ue_ngap_id, const uint64_t amf_ue_ngap_id,
      bstring nas_msg, uint8_t security_header_type, uint8_t& cause);

  /*
   * Handle Security Mode Reject message
   * @param [const uint32_t] ran_ue_ngap_id: RAN UE NGAP ID
   * @param [const uint64_t] amf_ue_ngap_id: AMF UE NGAP ID
   * @param [bstring] nas_msg: NAS Security Mode Reject message
   * @param [uint8_t&] cause: 5GMM cause when Security Mode Reject
   * procedure not accepted by the network
   * @return true if accepted by the network, otherwise return false
   */
  bool security_mode_reject_handle(
      const uint32_t ran_ue_ngap_id, const uint64_t amf_ue_ngap_id,
      bstring nas_msg, uint8_t& cause);

  /*
   * Handle Registration Complete message
   * @param [const uint32_t] ran_ue_ngap_id: RAN UE NGAP ID
   * @param [const uint64_t] amf_ue_ngap_id: AMF UE NGAP ID
   * @param [bstring] nas: NAS message
   * @param [uint8_t&] cause: 5GMM cause when Registration Complete
   * procedure not accepted by the network
   * @return true if accepted by the network, otherwise return false
   */
  bool registration_complete_handle(
      const uint32_t ran_ue_ngap_id, const uint64_t amf_ue_ngap_id,
      bstring nas_msg, uint8_t& cause);

  /*
   * Handle Service Request message
   * @param [std::shared_ptr<nas_context>&] nc: Pointer to the NAS context
   * @param [const uint32_t] ran_ue_ngap_id: RAN UE NGAP ID
   * @param [const uint64_t] amf_ue_ngap_id: AMF UE NGAP ID
   * @param [bstring] nas: NAS Service Request message
   * @param [uint8_t&] cause: 5GMM cause when service request procedure
   * not accepted by the network
   * @return true if process the request successfully, otherwise return false
   */
  bool service_request_handle(
      std::shared_ptr<nas_context> nc, const uint32_t ran_ue_ngap_id,
      const uint64_t amf_ue_ngap_id, bstring nas, uint8_t& cause);

  /*
   * Handle Service Request message with explicit uplink NAS count
   * @param [std::shared_ptr<nas_context>&] nc: Pointer to the NAS context
   * @param [const uint32_t] ran_ue_ngap_id: RAN UE NGAP ID
   * @param [const uint64_t] amf_ue_ngap_id: AMF UE NGAP ID
   * @param [bstring] nas: NAS Service Request message
   * @param [uint8_t] ulCount: Uplink NAS count
   * @param [uint8_t&] cause: 5GMM cause when service request procedure
   * not accepted by the network
   * @return true if process the request successfully, otherwise return false
   */
  bool service_request_handle(
      std::shared_ptr<nas_context> nc, const uint32_t ran_ue_ngap_id,
      const uint64_t amf_ue_ngap_id, bstring nas, uint32_t ulCount,
      uint8_t& cause);

  /*
   * Send Service Reject to the UE
   * @param [std::shared_ptr<nas_context>&] nc: Pointer to the NAS context
   * @param [uint8_t] cause: Cause
   * @return void
   */
  void send_service_reject(std::shared_ptr<nas_context>& nc, uint8_t cause);

  /*
   * Send Service Reject to the UE, addressed by the NGAP IDs only. Used when
   * no NAS context exists for the UE.
   * @param [const uint32_t] ran_ue_ngap_id: RAN UE NGAP ID
   * @param [const uint64_t] amf_ue_ngap_id: AMF UE NGAP ID
   * @param [uint8_t] cause: Cause
   * @return true if the message was encoded and sent, otherwise false
   */
  bool send_service_reject(
      const uint32_t ran_ue_ngap_id, const uint64_t amf_ue_ngap_id,
      uint8_t cause);

  /*
   * Handle Identity Response message
   * @param [const uint32_t] ran_ue_ngap_id: RAN UE NGAP ID
   * @param [const uint64_t] amf_ue_ngap_id: AMF UE NGAP ID
   * @param [bstring] nas: NAS Service Request message
   * @param [uint8_t&] cause: 5GMM cause when Identity Response procedure
   * not accepted by the network
   * @return true if accepted by the network, otherwise return false
   */
  bool identity_response_handle(
      const uint32_t ran_ue_ngap_id, const uint64_t amf_ue_ngap_id,
      bstring plain_msg, uint8_t& cause);

  /*
   * Handle UL NAS Transport message
   * @param [const uint32_t] ran_ue_ngap_id: RAN UE NGAP ID
   * @param [const uint64_t] amf_ue_ngap_id: AMF UE NGAP ID
   * @param [bstring] nas: NAS message
   * @param [const plmn_t&] plmnn: PLMN
   * @return void
   */
  void ul_nas_transport_handle(
      const uint32_t ran_ue_ngap_id, const uint64_t amf_ue_ngap_id, bstring nas,
      const plmn_t& plmn);

  /*
   * Send ITTI message DL NAS Buffer to task N2
   * @param [bstring&] nas_msg: NAS message
   * @param [const uint32_t] ran_ue_ngap_id: RAN UE NGAP ID
   * @param [const uint64_t] amf_ue_ngap_id: AMF UE NGAP ID
   * @return true if successful, otherwise return false
   */
  bool itti_send_dl_nas_buffer_to_task_n2(
      bstring& nas_msg, const uint32_t ran_ue_ngap_id,
      const uint64_t amf_ue_ngap_id);

  /*
   * Create Registration Reject message and send to the UE (using TASK N2)
   * @param [const uint32_t] ran_ue_ngap_id: RAN UE NGAP ID
   * @param [const uint64_t] amf_ue_ngap_id: AMF UE NGAP ID
   * @param [uint8_t] cause_value: Value for Cause IE in NAS message
   * @return void
   */
  void send_registration_reject_msg(
      const uint32_t ran_ue_ngap_id, const uint64_t amf_ue_ngap_id,
      const uint8_t cause_value);

  /*
   * Create Authentication Reject message and send to the UE (using TASK N2)
   * @param [const uint32_t] ran_ue_ngap_id: RAN UE NGAP ID
   * @param [const uint64_t] amf_ue_ngap_id: AMF UE NGAP ID
   * @param [uint8_t] cause_value: Value for Cause IE in NAS message
   * @return void
   */
  void send_authentication_reject_msg(
      const uint32_t ran_ue_ngap_id, const uint64_t amf_ue_ngap_id,
      uint8_t cause_value);

  /*
   * Get NAS's message type from message buffer
   * @param [uint8_t*] buf: pointer to the NAS buffer
   * @param [uint32_t] len: Length of the NAS buffer
   * @return NAS's message type
   */
  uint8_t get_nas_message_type(uint8_t* buf, uint32_t len);

  /*
   * Set PDU Session Status
   * @param [uint8_t] pdu_session_id: PDU Session ID
   * @param [uint16_t&] pdu_session_status: PDU Session Status
   * @return void
   */
  void set_pdu_session_status_inactive(
      uint8_t pdu_session_id, uint16_t& pdu_session_status);

  /*
   * Set PDU Session Reactivation Result
   * @param [uint8_t] pdu_session_id: PDU Session ID
   * @param [uint16_t&] pdu_session_reactivation_result: PDU Session
   * Reactivation Result
   * @return void
   */
  void set_pdu_session_reactivation_result(
      uint8_t pdu_session_id, uint16_t& pdu_session_reactivation_result);

  /*
   * Verify the current message according to the on-going NAS procedure
   * @param [const std::shared_ptr<nas_context>&] nc: pointer to UE NAS context
   * @param [uint8_t] message_type: NAS message type
   * @param [uint8_t] security_header_type: Security Header Type
   * @note This function is used to verify whether the current NAS message is
   * expected according to the current NAS procedure or not
   * @return bool, true if yes, otherwise return false
   */
  bool check_nas_message_for_current_procedure_running(
      const std::shared_ptr<nas_context>& nc, uint8_t message_type,
      uint8_t security_header_type);

  amf_event event_sub;

  /*
   * Build and send a Configuration Update Command (CUC) to the UE.
   * @param [std::shared_ptr<nas_context>&] nc: pointer to the UE NAS context
   * @param [bool] ack_requested: whether to request UE acknowledgement
   * @param [const std::optional<oai::nas::NssrgInformation>&] nssrg_ie:
   *        optional NSSRG Information IE to include in the CUC
   * @param [const std::optional<oai::nas::NsagInformation>&] nsag_ie:
   *        optional NSAG Information IE to include in the CUC
   * @param [const std::optional<oai::nas::PriorityIndicator>&] priority_ie:
   *        optional Priority Indicator IE to include in the CUC
   * @return true if the CUC was encoded and sent successfully
   */
  bool send_configuration_update_command(
      std::shared_ptr<nas_context>& nc, bool ack_requested,
      const std::optional<oai::nas::NssrgInformation>& nssrg_ie,
      const std::optional<oai::nas::NsagInformation>& nsag_ie,
      const std::optional<oai::nas::PriorityIndicator>& priority_ie);

  /*
   * Trigger an MPS indicator update via CUC (TS 24.501 §4.5.2 + §4.5.2A).
   * Per TS 24.501 §4.5.2 and §4.5.2A.
   * @param [std::shared_ptr<nas_context>] nc: pointer to the UE NAS context
   * @param [bool] new_mps_priority: new desired MPS priority/access-identity-1
   *        validity state (true = valid, false = not valid)
   * @return void
   */
  void trigger_mps_indicator_update(
      std::shared_ptr<nas_context> nc, bool new_mps_priority);

  /*
   * Handle Configuration Update Complete message (TS 24.501 §8.2.20)
   * @param [const uint32_t] ran_ue_ngap_id: RAN UE NGAP ID
   * @param [const uint64_t] amf_ue_ngap_id: AMF UE NGAP ID
   * @param [bstring] nas_msg: NAS Configuration Update Complete message
   * @param [uint8_t&] cause: 5GMM cause on failure
   * @return true if the message was processed successfully
   */
  bool configuration_update_complete_handle(
      const uint32_t ran_ue_ngap_id, const uint64_t amf_ue_ngap_id,
      bstring nas_msg, uint8_t& cause);

  void set_subscribed_nsag_info(
      const std::vector<oai::_3gpp::model::NsagInfo>& nsag_infos,
      std::vector<uint8_t>& subscribed_nsag_info);

 private:
  /*
   * Rekey the NAS ue_context on a 5G-GUTI re-registration / uplink-NAS
   * GUTI.
   * @param [const std::string&] guti: GUTI
   * @param [uint64_t] old_amf_id: old amf_ue_ngap_id
   * @param [uint64_t] new_amf_id: new amf_ue_ngap_id
   * @param [uint32_t] old_ran: old ran_ue_ngap_id
   * @param [uint32_t] new_ran: new ran_ue_ngap_id
   * @return std::shared_ptr<ue_context>: the old context is now updated with
   * new ids.
   */
  std::shared_ptr<ue_context> rekey_nas_owner_on_guti_rereg(
      const std::string& guti, uint64_t old_amf_id, uint64_t new_amf_id,
      uint32_t old_ran, uint32_t new_ran);

  /*
   * Retire the other UE contexts with the same SUPI as uc, left over from a
   * previous registration (e.g. when the UE's Deregistration was lost): stop
   * their mobile reachable/implicit deregistration timers, move their PDU
   * sessions to uc (the registration then releases those the UE no longer
   * has) and remove them. Must only be called once the UE is authenticated.
   * @param [const std::shared_ptr<ue_context>&] uc: current UE context
   * @return void
   */
  void retire_stale_ue_contexts(const std::shared_ptr<ue_context>& uc);

  /*
   * Release at the SMF the PDU sessions of uc that the UE no longer has:
   * those not in its PDU Session Status, or all of them on an initial
   * registration without it (TS 24.501 §5.5.1.3.4, §5.6.1.4.1)
   * @param [const std::shared_ptr<ue_context>&] uc: UE context
   * @param [const std::optional<uint16_t>&] pdu_session_status_opt: PDU
   * Session Status IE received from the UE
   * @param [bool] initial_registration: true for an initial registration
   * @return void
   */
  void release_pdu_sessions_inactive_in_ue(
      const std::shared_ptr<ue_context>& uc,
      const std::optional<uint16_t>& pdu_session_status_opt,
      bool initial_registration);

  /*
   * Close a paging transaction that this UE has just answered, and hand the
   * payloads buffered across it to TASK_AMF_APP for delivery.
   *
   * @param [const std::shared_ptr<ue_context>&] uc: UE context
   * @param [bool] deliver: true for SERVICE REQUEST and REGISTRATION REQUEST
   * (TS 24.501 section 5.6.2.2.1: the UE answered the page), false
   * for a UE-originating DEREGISTRATION REQUEST
   *
   * PRECONDITION, both values of `deliver`: the caller MUST have established
   * that the message which triggered the arm was integrity-protected and
   * passed verify_and_decipher_uplink_nas(). Only the SERVICE REQUEST arm gets
   * that for free; the REGISTRATION and DEREGISTRATION arms are reachable from
   * an unauthenticated InitialUEMessage and must test `integrity_verified`
   * before calling this. Calling it without that check hands anyone who can
   * observe a 5G-S-TMSI (broadcast in clear in RRC Paging) the ability to
   * consume or destroy another UE's buffered mobile-terminated payload.
   * @return void
   */
  void complete_paging_if_any(
      const std::shared_ptr<ue_context>& uc, bool deliver);

  /*
   * Abandon any paging transaction on this UE context: terminate it, free
   * every buffered downlink N1/N2 payload and remove the supervision-window
   * timer. A no-op for a UE that was never paged.
   *
   * This is NOT a paging response and it NEVER delivers, so it needs no
   * `integrity_verified` test - unlike complete_paging_if_any(), which does.
   *
   * INVARIANT IT EXISTS TO ENFORCE: nothing may unbind a ue_context's 5G-GUTI,
   * its SUPI or its nas_ctx while a paging transaction is open without first
   * calling this. The window timer resolves the context by SUPI ONLY, the
   * lazy TTL sweep needs a further push (which resolves by SUPI ONLY), and no
   * live code path in this tree destroys a ue_context once its nas_ctx is
   * null - so after any of those three unbinds the transaction and its buffer
   * are unreclaimable for the lifetime of the process. Today all three unbinds
   * happen together in exactly one function,
   * ue_initiate_de_registration_handle(), which is where this is called.
   *
   * @param [const std::shared_ptr<ue_context>&] uc: the UE context; may be null
   * @param [const char*] reason: logged against every dropped payload
   * @return void
   */
  void abandon_paging_transaction(
      const std::shared_ptr<ue_context>& uc, const char* reason);

  /*
   * Activate the UP of a PDU session at the SMF. If the SMF has no SM context
   * for it (404), remove the PDU session in the AMF, so the AMF does not send
   * a stale N2 SM information to the gNB. Other failures keep the session
   * @param [const std::shared_ptr<ue_context>&] uc: UE context
   * @param [uint8_t] pdu_session_id: PDU Session ID
   * @return false if the session is removed, otherwise true
   */
  bool activate_pdu_session_up_or_release(
      const std::shared_ptr<ue_context>& uc, uint8_t pdu_session_id);

  /*
   * After a PDU session is removed: if the UE did not send PDU Session Status,
   * set it from the PDU sessions that the AMF still has, so the UE also
   * releases the removed one
   * @param [const std::shared_ptr<ue_context>&] uc: UE context
   * @param [const std::optional<uint16_t>&] pdu_session_status_opt: PDU Session
   * Status from the UE
   * @param [uint16_t&] pdu_session_status: PDU Session Status to send
   */
  void set_pdu_session_status_after_release(
      const std::shared_ptr<ue_context>& uc,
      const std::optional<uint16_t>& pdu_session_status_opt,
      uint16_t& pdu_session_status);

  // for Event Handling
  bs2::connection ee_ue_location_report_connection;
  bs2::connection ee_ue_reachability_status_connection;
  bs2::connection ee_ue_registration_state_connection;
  bs2::connection ee_ue_connectivity_state_connection;
  bs2::connection ee_ue_loss_of_connectivity_connection;
  bs2::connection ee_ue_communication_failure_connection;

  mutable std::shared_mutex m_nas_context;

  static std::map<std::string, std::string> rand_record;
  mutable std::shared_mutex m_rand_record;

  oai::amf::nas::nas_state_machine nas_state_machine_;
  nas_timer_manager nas_timer_manager_;
  nas_procedure_manager nas_procedure_manager_;
};
}  // namespace amf_application

#endif
