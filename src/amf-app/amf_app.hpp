/*
 * SPDX-License-Identifier: LicenseRef-CSSL-1.0
 */

#ifndef _AMF_APP_H_
#define _AMF_APP_H_

#include <boost/thread.hpp>
#include <boost/thread/future.hpp>
#include <functional>
#include <map>
#include <optional>
#include <shared_mutex>
#include <unordered_set>

#include "N1MessageClass_anyOf.h"
#include "N2InformationClass_anyOf.h"
#include "NsiInformation.h"
#include "ProblemDetails.h"
#include "UeN1N2InfoSubscriptionCreateData.h"
#include "amf_config.hpp"
#include "amf_msg.hpp"
#include "amf_profile.hpp"
#include "amf_subscription.hpp"
#include "itti.hpp"
#include "itti_msg_amf_app.hpp"
#include "itti_msg_sbi.hpp"
#include "ue_context.hpp"
#include "ue_context_store.hpp"
#include "uint_generator.hpp"
#include "StatusChange.h"

// Forward declaration
class nas_context;

namespace amf_application {

#define TASK_AMF_APP_PERIODIC_STATISTICS (0)
#define TASK_AMF_MOBILE_REACHABLE_TIMER_EXPIRE (1)
#define TASK_AMF_IMPLICIT_DEREGISTRATION_TIMER_EXPIRE (2)
#define TASK_AMF_APP_TIMEOUT_NRF_HEARTBEAT (3)
#define TASK_AMF_APP_TIMEOUT_NRF_DEREGISTRATION (4)
#define TASK_AMF_APP_TIMEOUT_NRF_REGISTRATION (5)
#define TASK_AMF_T3550_TIMER_EXPIRE (6)
#define TASK_AMF_T3560_TIMER_EXPIRE (7)
#define TASK_AMF_T3570_TIMER_EXPIRE (8)
#define TASK_AMF_T3522_TIMER_EXPIRE (9)
#define TASK_AMF_T3555_TIMER_EXPIRE (10)
#define TASK_AMF_T3513_TIMER_EXPIRE (11)
#define TASK_AMF_T3565_TIMER_EXPIRE (12)
// One-shot paging-response supervision window (TS 23.502 section 4.2.3.3: "The
// AMF supervises the paging procedure with a timer"). This is NOT T3513 and its
// expiry never re-pages: it only terminates the transaction and reclaims the
// buffered downlink payloads. TASK_AMF_T3513_TIMER_EXPIRE (11) is deliberately
// NOT reused - that number belongs to the retransmission timer of a later
// phase. arg2_user carries the 5G-GUTI, because the amf_ue_ngap_id changes when
// a paging response rekeys the UE context.
#define TASK_AMF_PAGING_WINDOW_EXPIRE (13)

class amf_app {
 private:
  inline static uint32_t amf_app_ue_ngap_id_generator = 1;
  amf_profile nf_instance_profile;
  std::string amf_instance_id;
  std::map<std::string, timer_id_t> timer_nrfs_heartbeat;

  oai::utils::uint_generator<uint32_t> evsub_id_generator;
  std::map<
      std::pair<evsub_id_t, amf_event_type_t>,
      std::shared_ptr<amf_subscription>>
      amf_event_subscriptions;
  mutable std::shared_mutex m_amf_event_subscriptions;

  ue_context_store ue_context_store_;

  mutable std::shared_mutex m_sbi_response_handlers;
  std::map<uint32_t, boost::shared_ptr<boost::promise<nlohmann::json>>>
      sbi_response_handlers;

  oai::utils::uint_generator<uint32_t> n1n2sub_id_generator;
  std::map<
      std::pair<std::string, uint32_t>,
      std::shared_ptr<oai::_3gpp::model::UeN1N2InfoSubscriptionCreateData>>
      n1n2_message_subscribe;
  mutable std::shared_mutex m_n1n2_message_subscribe;

  std::map<
      n1n2sub_id_t,
      std::shared_ptr<oai::_3gpp::model::NonUeN2InfoSubscriptionCreateData>>
      non_ue_n2_info_subscribe;
  mutable std::shared_mutex m_non_ue_n2_info_subscribe;

  std::unordered_set<std::string> registered_nrfs;

  oai::utils::uint_generator<uint32_t> amf_status_change_sub_id_generator;

  std::map<std::string, std::shared_ptr<oai::_3gpp::model::SubscriptionData>>
      amf_status_change_subscriptions;
  mutable std::shared_mutex m_amf_status_change_subscriptions;

 public:
  explicit amf_app();
  amf_app(amf_app const&) = delete;
  virtual ~amf_app();
  void operator=(amf_app const&) = delete;

  void start();

  /**
   * Stop all the ongoing processes and send NF deregistration towards NRF
   */
  void stop();

  /*
   * Generate AMF UE NGAP ID
   * @return generated ID
   */
  uint64_t generate_amf_ue_ngap_id();

  /*
   * Handle ITTI message (NAS Signalling Establishment Request: Registration
   * Request, Service Request )
   * @param [itti_nas_signalling_establishment_request&]: ITTI message
   * @return void
   */
  void handle_itti_message(itti_nas_signalling_establishment_request& itti_msg);

  /*
   * Handle ITTI message (N1N2MessageTransferRequest)
   * @param [itti_n1n2_message_transfer_request&]: ITTI message
   * @return void
   */
  void handle_itti_message(itti_n1n2_message_transfer_request& itti_msg);

  /*
   * Handle ITTI message (the downlink N1/N2 payloads buffered across a paging
   * transaction, handed over by TASK_AMF_N1 once the UE answered the page).
   * The message owns its payloads and frees them when it is destroyed; this
   * handler only borrows them.
   * @param [itti_paging_payload_delivery&]: ITTI message
   * @return void
   */
  void handle_itti_message(itti_paging_payload_delivery& itti_msg);

  /*
   * Handle ITTI message (NonUeN2MessageTransferRequest)
   * @param [itti_non_ue_n2_message_transfer_request&]: ITTI message
   * @return void
   */
  void handle_itti_message(itti_non_ue_n2_message_transfer_request& itti_msg);

  /*
   * Handle ITTI message (SBI N1 Message Notification)
   * @param [itti_sbi_n1_message_notification&]: ITTI message
   * @return void
   */
  void handle_itti_message(itti_sbi_n1_message_notification& itti_msg);

  /*
   * Handle ITTI message (SBI N1N2 Message Subscribe)
   * @param [itti_sbi_n1n2_subscribe_message&]: ITTI message
   * @return void
   */
  void handle_itti_message(itti_sbi_n1n2_message_subscribe& itti_msg);

  /*
   * Handle ITTI message (SBI N1N2 Message UnSubscribe)
   * @param [itti_sbi_n1n2_unsubscribe_message&]: ITTI message
   * @return void
   */
  void handle_itti_message(itti_sbi_n1n2_message_unsubscribe& itti_msg);

  /*
   * Handle ITTI message (SBI NON UE N2 Info Subscribe)
   * @param [itti_sbi_non_ue_n2_info_subscribe&]: ITTI message
   * @return void
   */
  void handle_itti_message(itti_sbi_non_ue_n2_info_subscribe& itti_msg);

  /*
   * Handle ITTI message (SBI NON UE N2 Info Unsubscribe)
   * @param [itti_sbi_non_ue_n2_info_unsubscribe&]: ITTI message
   * @return void
   */
  void handle_itti_message(itti_sbi_non_ue_n2_info_unsubscribe& itti_msg);

  /*
   * Handle ITTI message (SBI PDU Session Release Notification)
   * @param [itti_sbi_pdu_session_release_notif&]: ITTI message
   * @return void
   */
  void handle_itti_message(itti_sbi_pdu_session_release_notif& itti_msg);

  /*
   * Handle ITTI message (SBI AMF configuration)
   * @param [itti_sbi_amf_configuration&]: ITTI message
   * @return void
   */
  void handle_itti_message(itti_sbi_amf_configuration& itti_msg);

  /*
   * Handle ITTI message (Update AMF configuration)
   * @param [itti_sbi_update_amf_configuration&]: ITTI message
   * @return void
   */
  void handle_itti_message(itti_sbi_update_amf_configuration& itti_msg);

  /*
   * Handle ITTI message (Register NF Instance Response)
   * @param [itti_sbi_register_nf_instance_response&]: ITTI message
   * @return void
   */
  void handle_itti_message(itti_sbi_register_nf_instance_response& itti_msg);

  /*
   * Handle ITTI message (Update NF Instance Response)
   * @param [itti_sbi_update_nf_instance_response&]: ITTI message
   * @return void
   */
  void handle_itti_message(itti_sbi_update_nf_instance_response& itti_msg);

  /*
   * Handle ITTI message (Deregister NF Instance Response)
   * @param [itti_sbi_deregister_nf_instance_response&]: ITTI message
   * @return void
   */
  void handle_itti_message(itti_sbi_deregister_nf_instance_response& itti_msg);

  /*
   * Handle ITTI message (Register with UDM Response)
   * @param [itti_sbi_register_with_udm_response&]: ITTI message
   * @return void
   */
  void handle_itti_message(itti_sbi_register_with_udm_response& itti_msg);

  /*
   * Handle ITTI message (Retrieve AM Data Response)
   * @param [itti_sbi_retrieve_am_data_response&]: ITTI message
   * @return void
   */
  void handle_itti_message(itti_sbi_retrieve_am_data_response& itti_msg);

  /*
   * Handle ITTI message (retrieve a UE's SMF Selection Subscription Data)
   * @param [itti_sbi_retrieve_smf_selection_subscription_data_response&]: ITTI
   * message
   * @return void
   */
  void handle_itti_message(
      itti_sbi_retrieve_smf_selection_subscription_data_response& itti_msg);

  /*
   * Handle ITTI message (AM Policy Association response)
   * @param [itti_sbi_am_policy_association_response&]: ITTI
   * message
   * @return void
   */
  void handle_itti_message(itti_sbi_am_policy_association_response& itti_msg);

  /*
   * Handle ITTI message (AM Policy Association Termination response)
   * @param [itti_sbi_am_policy_association_termination_response&]: ITTI
   * message
   * @return void
   */
  void handle_itti_message(
      itti_sbi_am_policy_association_termination_response& itti_msg);

  /*
   * Handle ITTI message (AM Policy Association Update response)
   * @param [itti_sbi_am_policy_association_update_response&]: ITTI
   * message
   * @return void
   */
  void handle_itti_message(
      itti_sbi_am_policy_association_update_response& itti_msg);

  /*
   * Handle ITTI message (AM Policy Association Retrieval response)
   * @param [itti_sbi_am_policy_association_retrieval_response&]: ITTI
   * message
   * @return void
   */
  void handle_itti_message(
      itti_sbi_am_policy_association_retrieval_response& itti_msg);

  /*
   * Handle ITTI message (AM Policy Update Notification)
   * @param [itti_sbi_am_policy_update_notification&]: ITTI
   * message
   * @return void
   */
  void handle_itti_message(itti_sbi_am_policy_update_notification& itti_msg);

  /*
   * Handle ITTI message (AM Policy Association Termination Notification)
   * @param [itti_sbi_am_policy_association_termination_notification&]: ITTI
   * message
   * @return void
   */
  void handle_itti_message(
      itti_sbi_am_policy_association_termination_notification& itti_msg);

  /*
   * Handle ITTI message (Nudm_SDM Notification)
   * @param [itti_sbi_nudm_sdm_notification&]: ITTI message
   * @return void
   */
  void handle_itti_message(itti_sbi_nudm_sdm_notification& itti_msg);

  /*
   * Subscribe for UDM SDM notifications for a given UE
   * @param [const std::shared_ptr<ue_context>&] uc: UE context
   * @return void
   */
  void subscribe_sdm_notifications(const std::shared_ptr<ue_context>& uc) const;

  /*
   * Unsubscribe from UDM SDM notifications for a given UE
   * @param [const std::shared_ptr<ue_context>&] uc: UE context
   * @return void
   */
  void unsubscribe_sdm_notifications(
      const std::shared_ptr<ue_context>& uc) const;

  /*
   * Handle ITTI message (UE Context In SMF Data Retrieval response)
   * @param [itti_sbi_ue_context_in_smf_data_retrieval_response&]: ITTI
   * message
   * @return void
   */
  void handle_itti_message(
      itti_sbi_ue_context_in_smf_data_retrieval_response& itti_msg);

  /*
   * Handle ITTI message (AMF Status Change Subscribe Request)
   * @param [itti_sbi_amf_status_change_subscribe_request&]: ITTI
   * message
   * @return void
   */
  void handle_itti_message(
      itti_sbi_amf_status_change_subscribe_request& itti_msg);

  /*
   * Handle ITTI message (AMF Status Change Unsubscribe Request)
   * @param [itti_sbi_amf_status_change_unsubscribe_request&]: ITTI
   * message
   * @return void
   */
  void handle_itti_message(
      itti_sbi_amf_status_change_unsubscribe_request& itti_msg);

  /*
   * Handle ITTI message (AMF Status Change Subscribe Modify)
   * @param [itti_sbi_amf_status_change_subscribe_modify&]: ITTI
   * message
   * @return void
   */
  void handle_itti_message(
      itti_sbi_amf_status_change_subscribe_modify& itti_msg);

  /*
   * Handle ITTI message (Provide Domain Selection Info)
   * @param [itti_sbi_provide_domain_selection_info&]: ITTI
   * message
   * @return void
   */
  void handle_itti_message(itti_sbi_provide_domain_selection_info& itti_msg);

  /*
   * Handle ITTI message (Provide Location Info)
   * @param [itti_sbi_provide_location_info&]: ITTI
   * message
   * @return void
   */
  void handle_itti_message(itti_sbi_provide_location_info& itti_msg);

  /*
   * Trigger AMF Registration for 3GPP Access towards UDM
   * @param [const std::shared_ptr<ue_context>&] uc: UE context
   * @return void
   */
  void register_3gpp_access(const std::shared_ptr<ue_context>& uc) const;

  /*
   * Retrieve a UE's Access and Mobility Subscription Data from UDM.
   * @param [const std::shared_ptr<ue_context>&] uc: UE context
   * @param [const std::shared_ptr<nas_context>&] nc: NAS context (MPS field)
   * @return void
   */
  void get_access_and_mobility_subscription_data(
      const std::shared_ptr<ue_context>& uc,
      const std::shared_ptr<nas_context>& nc) const;

  /*
   * Request to retrieve a SMF Selection Subcription Data from UDM
   * @param [const std::shared_ptr<ue_context>&] uc: UE context
   * @return void
   */
  void get_smf_selection_subscription_data(
      const std::shared_ptr<ue_context>& uc) const;

  /*
   * Perform PCF discovery to retrieve PCF's info from the corresponding NRF
   * @param [std::shared_ptr<ue_context>&] uc: UE context
   * @return void
   */
  void discover_pcf(std::shared_ptr<ue_context>& uc) const;

  /*
   * Perform AM Policy Association with the PCF
   * @param [const std::shared_ptr<ue_context>&] uc: UE context
   * @return void
   */
  void perform_am_policy_association(
      const std::shared_ptr<ue_context>& uc) const;

  /*
   * Perform AM Policy Association Termination with the PCF
   * @param [const std::shared_ptr<ue_context>&] uc: UE context
   * @return void
   */
  void perform_am_policy_association_termination(
      const std::shared_ptr<ue_context>& uc) const;

  /*
   * Obtain updated policies for an AM Policy Association Termination with the
   * PCF
   * @param [std::shared_ptr<ue_context>&] uc: UE context
   * @return void
   */
  void perform_am_policy_association_update(
      const std::shared_ptr<ue_context>& uc) const;

  /*
   * Retrieve policies for an AM Policy Association with the
   * PCF
   * @param [std::shared_ptr<ue_context>&] uc: UE context
   * @return void
   */
  void get_am_policy_association(const std::shared_ptr<ue_context>& uc) const;

  /*
   * Retrieve UE Context In SMF Data with the UDM
   * @param [std::shared_ptr<ue_context>&] uc: UE context
   * @return void
   */
  void get_ue_context_in_smf_data(const std::shared_ptr<ue_context>& uc) const;

  /*
   * Get the current AMF's configuration
   * @param [nlohmann::json&]: json_data: Store AMF configuration
   * @return true if success, otherwise return false
   */
  bool read_amf_configuration(nlohmann::json& json_data) const;

  /*
   * Update AMF configuration
   * @param [nlohmann::json&]: json_data: New AMF configuration
   * @return true if success, otherwise return false
   */
  bool update_amf_configuration(nlohmann::json& json_data);

  /*
   * Find the UE Context associated with AMF UE NGAP ID
   * @param [uint64_t] amf_ue_ngap_id: AMF UE NGAP ID
   * @return the ue_context if found, otherwise return nullptr
   */
  std::shared_ptr<ue_context> get_ue_context(uint64_t amf_ue_ngap_id) const;

  /*
   * Store an UE context associated with AMF UE NGAP ID
   * @param [uint64_t] amf_ue_ngap_id: AMF UE NGAP ID
   * @param [std::shared_ptr<ue_context>&] uc: pointer to UE context
   * @return void
   */
  void set_ue_context(
      uint64_t amf_ue_ngap_id, const std::shared_ptr<ue_context>& uc);

  /*
   * Remove UE context associated with AMF UE NGAP ID
   * @param [uint64_t] amf_ue_ngap_id: AMF UE NGAP ID
   * @return true if successful, otherwise return false
   */

  bool remove_ue_context(uint64_t amf_ue_ngap_id);

  /*
   * Find the UE Context associated with SUPI
   * @param [const std::string&] supi: SUPI
   * @return the ue_context if found, otherwise return nullptr
   */
  std::shared_ptr<ue_context> get_ue_context(const std::string& supi) const;

  /*
   * Store an UE context associated with a SUPI
   * @param [const std::string&] supi: UE SUPI
   * @param [const std::shared_ptr<ue_context>&] uc: pointer to UE context
   * @return void
   */
  void set_ue_context(
      const std::string& supi, const std::shared_ptr<ue_context>& uc);

  /*
   * Find the UE Context associated with an AMF UE NGAP ID
   * @param [uint64_t] amf_ue_ngap_id: AMF UE NGAP ID
   * @return the ue_context if found, otherwise return nullptr
   */
  std::shared_ptr<ue_context> find_ue_by_amf_ue_ngap_id(
      uint64_t amf_ue_ngap_id) const;

  /*
   * Find the UE Context associated with a GUTI
   * @param [const std::string&] guti: GUTI
   * @return the ue_context if found, otherwise return nullptr
   */
  std::shared_ptr<ue_context> find_ue_by_guti(const std::string& guti) const;

  /*
   * Find the UE Context associated with <ran_ue_ngap_id, gnb_id>
   * @param [uint32_t] ran_ue_ngap_id: RAN UE NGAP ID
   * @param [uint32_t] gnb_id: gNB ID
   * @return the ue_context if found, otherwise return nullptr
   */
  std::shared_ptr<ue_context> find_ue_by_ran_gnb(
      uint32_t ran_ue_ngap_id, uint32_t gnb_id) const;

  /*
   * Bind a GUTI to a UE Context (erases the context's previously-bound GUTI)
   * @param [const std::string&] guti: GUTI
   * @param [const std::shared_ptr<ue_context>&] uc: pointer to UE context
   * @return void
   */
  void bind_guti(
      const std::string& guti, const std::shared_ptr<ue_context>& uc);

  /*
   * Bind <ran_ue_ngap_id, gnb_id> to a UE Context
   * @param [uint32_t] ran_ue_ngap_id: RAN UE NGAP ID
   * @param [uint32_t] gnb_id: gNB ID
   * @param [const std::shared_ptr<ue_context>&] uc: pointer to UE context
   * @return void
   */
  void bind_ran_gnb(
      uint32_t ran_ue_ngap_id, uint32_t gnb_id,
      const std::shared_ptr<ue_context>& uc);

  /*
   * Unbind a GUTI from the by-GUTI index, if it is still bound to owner
   * @param [const std::string&] guti: GUTI
   * @param [const std::shared_ptr<ue_context>&] owner: expected UE context
   * (nullptr: only an expired entry is removed)
   * @return void
   */
  void unbind_guti(
      const std::string& guti, const std::shared_ptr<ue_context>& owner);

  /*
   * Unbind a SUPI from the by-SUPI index, if it is still bound to owner
   * @param [const std::string&] supi: SUPI
   * @param [const std::shared_ptr<ue_context>&] owner: expected UE context
   * (nullptr: only an expired entry is removed)
   * @return void
   */
  void unbind_supi(
      const std::string& supi, const std::shared_ptr<ue_context>& owner);

  /*
   * Unbind <ran_ue_ngap_id, gnb_id> from the by-<ran,gnb> index, if it is
   * still bound to owner
   * @param [uint32_t] ran_ue_ngap_id: RAN UE NGAP ID
   * @param [uint32_t] gnb_id: gNB ID
   * @param [const std::shared_ptr<ue_context>&] owner: expected UE context
   * (nullptr: only an expired entry is removed)
   * @return void
   */
  void unbind_ran_gnb(
      uint32_t ran_ue_ngap_id, uint32_t gnb_id,
      const std::shared_ptr<ue_context>& owner);

  /*
   * Apply fn to every UE Context (null entries are skipped). The callback
   * runs while the store's shared lock is held; it must not call back into the
   * store.
   * @param [const std::function<void(const std::shared_ptr<ue_context>&)>&] fn
   * @return void
   */
  void for_each_ue_context(
      const std::function<void(const std::shared_ptr<ue_context>&)>& fn) const;

  /*
   * amf_ue_ngap_id reassignment: move the owner entry old_id -> new_id.
   * Used when the ue_context is re-stamped with a new AMF UE NGAP ID
   * (GUTI re-reg / uplink-NAS GUTI), NOT for handover.
   * @param [uint64_t] old_amf_ue_ngap_id: current AMF UE NGAP ID
   * @param [uint64_t] new_amf_ue_ngap_id: new AMF UE NGAP ID
   * @return the surviving ue_context, or nullptr if old_amf_ue_ngap_id absent
   */
  std::shared_ptr<ue_context> rekey_ue_context(
      uint64_t old_amf_ue_ngap_id, uint64_t new_amf_ue_ngap_id);

  /*
   * Get a PDU Session Context associated with a SUPI and a PDU Session ID
   * @param [const std::string&] supi: UE SUPI
   * @param [ const std::uint8_t] pdu_session_id: PDU Session ID
   * @param [const std::shared_ptr<pdu_session_context>&] psc: pointer to the
   * PDU Session Context
   * @return true if found, otherwise false
   */
  bool get_pdu_session_context(
      const std::string& supi, const std::uint8_t pdu_session_id,
      std::shared_ptr<pdu_session_context>& psc) const;

  /*
   * Get a list of PDU Session Contexts associated with a SUPI
   * @param [const std::string&] supi: UE SUPI
   * @param [std::vector<std::shared_ptr<pdu_session_context>>&] sessions_ctx:
   * vector of contexts
   * @return true if found, otherwise false
   */
  bool get_pdu_sessions_context(
      const std::string& supi,
      std::vector<std::shared_ptr<pdu_session_context>>& sessions_ctx) const;

  /*
   * Update PDU Session Context status
   * @param [const std::string&] supi: UE SUPI
   * @param [uint8_t] pdu_session_id: PDU Session ID
   * @param [const oai::_3gpp::model::SmContextStatusNotification&]
   * statusNotification: Notification information received from SMF
   * @return true if success, otherwise false
   */
  bool update_pdu_sessions_context(
      const std::string& supi, uint8_t pdu_session_id,
      const oai::_3gpp::model::SmContextStatusNotification& statusNotification);

  /*
   * Generate a random TMSI
   * @param void
   * @return generated value in uint32_t
   */
  uint32_t generate_random_tmsi();

  /*
   * Create a 5G GUTI from PLMN/TMSI
   * @param [const uint32_t] ranid: RAN UE NGAP ID
   * @param [const long] amfid: AMF UE NGAP ID
   * @param [std::string&] MCC: Mobile Country Code
   * @param [std::string&] MNC: Mobile Network Code
   * @param [uint32_t&] tmsi: Generated TMSI
   * @return true if generated successfully, otherwise return false
   */
  bool generate_5g_guti(
      const uint32_t ranid, const long amfid, std::string& mcc,
      std::string& mnc, uint32_t& tmsi);

  /*
   * Open a paging transaction for a CM-IDLE UE and buffer the downlink N1/N2
   * payload that triggered it.
   *
   * `buffered` is an rvalue REFERENCE, so the record itself stays in the
   * caller's scope. On every path - including every early return - it is
   * either moved into the UE context's pending buffer (leaving the caller's
   * object empty) or left untouched; the caller's scope then frees whatever it
   * still owns. Its bstrings are therefore freed exactly once on every path.
   *
   * @param [const std::shared_ptr<ue_context>&] uc: UE context (may be null)
   * @param [buffered_n1n2_t&&] buffered: the payload to deliver once the UE
   * answers; the caller must have set its `expires_at`
   * @param [std::optional<uint8_t>] ppi: PPI of the triggering transfer, if
   * present; only used to fill the PAGING's optional Paging Priority IE
   * @return true if the payload is accounted for by a paging transaction
   * (started now or already running), false if nothing will page for it
   */
  bool start_paging(
      const std::shared_ptr<ue_context>& uc, buffered_n1n2_t&& buffered,
      std::optional<uint8_t> ppi);

  /*
   * Whether a downlink N1/N2 SM payload for this UE must be buffered and the
   * UE paged (CM-IDLE) rather than delivered now (CM-CONNECTED). This is the
   * single decision used both by the SBI layer to choose 202
   * ATTEMPTING_TO_REACH_UE vs 200 N1_N2_TRANSFER_INITIATED, and by the
   * N1N2MessageTransfer handler to choose paging vs direct delivery (TS 29.518
   * §5.2.2.3.1, TS 23.502 §4.2.3.3). The PPI plays no part in it.
   *
   * @param [const std::string&] supi: UE's SUPI
   * @return true if the UE is CM-IDLE
   */
  bool is_ue_cm_idle(const std::string& supi) const;

  /*
   * Log one error per downlink N1/N2 payload that is being thrown away, and
   * name the N1N2 transfer failure notification URI that a later phase will
   * send to. Shared by every drop path - the ones on TASK_AMF_APP and the
   * paging-response one on TASK_AMF_N1 - so that a dropped payload always
   * leaves the same trace; the caller passes its own logger.
   *
   * @param [const oai::logger::printf_logger&] logger: caller's logger
   * @param [const std::string&] guti: 5G-GUTI the transaction was keyed on
   * @param [const char*] reason: why the payloads are being dropped
   * @param [const std::vector<buffered_n1n2_t>&] records: payloads dropped
   * @return void
   */
  static void log_dropped_payloads(
      const oai::logger::printf_logger& logger, const std::string& guti,
      const char* reason, const std::vector<buffered_n1n2_t>& records);

  /*
   * Terminate a paging transaction that never got off the ground and reclaim
   * everything buffered for it. No-op if the transaction has already been
   * terminated by another path.
   * @param [const std::shared_ptr<ue_context>&] uc: UE context (non-null)
   * @param [const std::string&] guti: 5G-GUTI, for the logs
   * @param [const char*] reason: why the payloads are being dropped
   * @return void
   */
  void abandon_paging(
      const std::shared_ptr<ue_context>& uc, const std::string& guti,
      const char* reason);

  /*
   * Handle the expiry of the paging-response supervision window: terminate the
   * transaction and reclaim its buffered payloads. NEVER re-pages.
   * @param [timer_id_t] timer_id: the expiring timer, matched against the
   * transaction in flight so that a stale expiry is inert
   * @param [const std::string&] supi: SUPI the window timer was keyed on
   * @return void
   */
  void paging_window_timeout(timer_id_t timer_id, const std::string& supi);

  /*
   * Send one downlink N1 SM / N2 SM payload to a CM-CONNECTED UE. This is the
   * single delivery implementation: the N1N2MessageTransfer path of a UE that
   * was already connected and the paging-response path of a UE that has just
   * answered a page both go through it, so the two cannot drift.
   *
   * @param [const std::shared_ptr<ue_context>&] uc: UE context (may be null)
   * @param [bstring] n1sm: N1 SM container
   * @param [bool] is_n1sm_set: whether n1sm is present
   * @param [bstring] n2sm: N2 SM container
   * @param [bool] is_n2sm_set: whether n2sm is present
   * @param [const std::string&] n2sm_info_type: N2 SM info type
   * @param [uint8_t] pdu_session_id: PDU session id
   * @return void
   */
  void send_dl_n1n2(
      const std::shared_ptr<ue_context>& uc, bstring n1sm, bool is_n1sm_set,
      bstring n2sm, bool is_n2sm_set, const std::string& n2sm_info_type,
      uint8_t pdu_session_id);

  /*
   * Generate an Event Exposure Subscription ID
   * @param [void]
   * @return the generated reference
   */
  evsub_id_t generate_ev_subscription_id();

  /*
   * Generate an N1N2MessageSubscribe ID
   * @param [void]
   * @return the generated reference
   */
  n1n2sub_id_t generate_n1n2_message_subscription_id();

  /*
   * Add an N1N2MessageSubscribe subscription to the list
   * @param [const std::string&] ue_ctx_id: UE Context ID
   * @param [const n1n2sub_id_t&] sub_id: Subscription ID
   * @param
   * [std::shared_ptr<oai::_3gpp::model::UeN1N2InfoSubscriptionCreateData>]
   * oai::_3gpp::model::UeN1N2InfoSubscriptionCreateData: a shared pointer
   * stored information of the subscription
   * @return void
   */
  void add_n1n2_message_subscription(
      const std::string& ue_ctx_id, const n1n2sub_id_t& sub_id,
      std::shared_ptr<oai::_3gpp::model::UeN1N2InfoSubscriptionCreateData>&
          subscription);

  /*
   * Remove an N1N2MessageSubscribe subscription from the list
   * @param [const std::string&] ue_ctx_id: UE Context ID
   * @param [const std::string&] sub_id: Subscription ID
   * @return true if the subscription is deleted successfully, otherwise return
   * false
   */
  bool remove_n1n2_message_subscription(
      const std::string& ue_ctx_id, const std::string& sub_id);

  /*
   * Find the subscriptions matched with certain conditions
   * @param [const std::string&] ue_ctx_id: UE Context ID
   * @param
   * [std::optional<oai::_3gpp::model::N1MessageClass_anyOf::eN1MessageClass_anyOf>&]
   * n1_message_class: Type of N1 Message
   * @param
   * [std::optional<oai::_3gpp::model::N2InformationClass_anyOf::eN2InformationClass_anyOf>&]
   * n2_info_class: Type of N2 Message
   * @param [std::map<n1n2sub_id_t,
   * std::shared_ptr<oai::_3gpp::model::UeN1N2InfoSubscriptionCreateData>>&]
   * subscriptions: list of subscriptions matched
   * @return void
   */
  void find_n1n2_info_subscriptions(
      const std::string& ue_ctx_id,
      std::optional<
          oai::_3gpp::model::N1MessageClass_anyOf::eN1MessageClass_anyOf>&
          n1_message_class,
      std::optional<oai::_3gpp::model::N2InformationClass_anyOf::
                        eN2InformationClass_anyOf>& n2_info_class,
      std::map<
          n1n2sub_id_t,
          std::shared_ptr<oai::_3gpp::model::UeN1N2InfoSubscriptionCreateData>>&
          subscriptions);

  /*
   * Add an NonUEN2InfoSubscribe subscription to the list
   * @param [const n1n2sub_id_t&] sub_id: Subscription ID
   * @param
   * [std::shared_ptr<oai::_3gpp::model::NonUeN2InfoSubscriptionCreateData>]
   * subscription_data: a shared pointer stored information of the subscription
   * @return void
   */
  void add_non_ue_n2_info_subscription(
      const n1n2sub_id_t& sub_id,
      std::shared_ptr<oai::_3gpp::model::NonUeN2InfoSubscriptionCreateData>&
          subscription_data);

  /*
   * Remove an NonUEN2InfoSubscribe subscription from the list
   * @param [const std::string&] sub_id: Subscription ID
   * @return true if the subscription is deleted successfully, otherwise return
   * false
   */
  bool remove_non_ue_n2_info_subscription(const std::string& sub_id);

  /*
   * Find the subscriptions matched with certain conditions
   * @param [const std::string&] nf_id: NF Id
   * @param
   * [std::optional<oai::_3gpp::model::N2InformationClass_anyOf::eN2InformationClass_anyOf>&]
   * n2_info_class: Type of N2 Message
   * @param [std::map<n1n2sub_id_t,
   * std::shared_ptr<oai::_3gpp::model::NonUeN2InfoSubscriptionCreateData>>&]
   * subscriptions: list of subscriptions matched
   * @return void
   */
  void find_non_ue_n2_info_subscriptions(
      const std::string& nf_id,
      const oai::_3gpp::model::N2InformationClass_anyOf::
          eN2InformationClass_anyOf& n2_info_class,
      std::map<
          n1n2sub_id_t,
          std::shared_ptr<
              oai::_3gpp::model::NonUeN2InfoSubscriptionCreateData>>&
          subscriptions);

  /*
   * Trigger NF instance registration to NRF
   * @param [void]
   * @return void
   */
  void register_to_nrf();

  /*
   * Trigger NF instance registration to a NRF
   * @param [const std::string&] nrf_uri: NRF's URI
   * @return void
   */
  void register_to_nrf(const std::string& nrf_uri);

  /*
   * Get a list of suitable NRFs from a NSSF
   * @param [std::unordered_set<std::string>&] nrfs: store the list of NRF's URI
   * @return void
   */
  void get_nrfs(std::unordered_set<std::string>& nrfs);

  /*
   * Handle Event Exposure Msg from NF
   * @param [std::shared_ptr<itti_sbi_event_exposure_request>&] Request message
   * @return [evsub_id_t] ID of the created subscription
   */
  evsub_id_t handle_event_exposure_subscription(
      std::shared_ptr<itti_sbi_event_exposure_request> msg);

  /*
   * Handle Unsubscribe Request from an NF
   * @param [const std::string&] subscription_id: Subscription ID
   * @return true if the subscription is unsubscribed successfully, otherwise
   * return false
   */
  bool handle_event_exposure_delete(const std::string& subscription_id);

  /*
   * Handle NF status notification (e.g., when an UPF becomes available)
   * @param [std::shared_ptr<itti_sbi_notification_data>& ] msg: message
   * @param [oai::_3gpp::model::ProblemDetails& ] problem_details
   * @param [uint32_t&] http_code
   * @return true if handle successfully, otherwise return false
   */
  bool handle_nf_status_notification(
      std::shared_ptr<itti_sbi_notification_data>& msg,
      oai::_3gpp::model::ProblemDetails& problem_details, uint32_t& http_code);

  /*
   * Handle a request to determine location from LMF
   * @param void
   * return void
   */
  void handle_determine_location_request();

  /*
   * Generate a random UUID for AMF instance
   * @param [void]
   * @return void
   */
  void generate_uuid();

  /*
   * Add an Event Subscription to the list
   * @param [const evsub_id_t&] sub_id: Subscription ID
   * @param [const amf_event_t&] ev: Event type
   * @param [std::shared_ptr<amf_subscription>] ss: a shared pointer stored
   * information of the subscription
   * @return void
   */
  void add_event_subscription(
      const evsub_id_t& sub_id, const amf_event_type_t& ev,
      std::shared_ptr<amf_subscription> ss);

  /*
   * Remove an Event Subscription from the list
   * @param [const evsub_id_t&] sub_id: Subscription ID
   * @return bool
   */
  bool remove_event_subscription(const evsub_id_t& sub_id);

  /*
   * Get a list of subscription associated with a particular event
   * @param [const amf_event_t] ev: Event type
   * @param [std::vector<std::shared_ptr<amf_subscription>>&] subscriptions:
   * store the list of the subscription associated with this event type
   * @return void
   */
  void get_ee_subscriptions(
      const amf_event_type_t& ev,
      std::vector<std::shared_ptr<amf_subscription>>& subscriptions);

  /*
   * Get a list of subscription associated with a particular event
   * @param [const evsub_id_t&] sub_id: Subscription ID
   * @param [std::vector<std::shared_ptr<amf_subscription>>&] subscriptions:
   * store the list of the subscription associated with this event type
   * @return void
   */
  void get_ee_subscriptions(
      const evsub_id_t& sub_id,
      std::vector<std::shared_ptr<amf_subscription>>& subscriptions);

  /*
   * Get a list of subscription associated with a particular event
   * @param [const amf_event_t] ev: Event type
   * @param [std::string&] supi: SUPI
   * @param [std::vector<std::shared_ptr<amf_subscription>>&] subscriptions:
   * store the list of the subscription associated with this event type
   * @return void
   */
  void get_ee_subscriptions(
      const amf_event_type_t& ev, std::string& supi,
      std::vector<std::shared_ptr<amf_subscription>>& subscriptions);

  /*
   * Generate a AMF profile for this instance
   * @param [void]
   * @return void
   */
  void generate_amf_profile();

  /*
   * Send request to SBI task to trigger NF instance deregistration to NRF
   * @param [void]
   * @return void
   */
  void deregister_to_nrf();

  /*
   * Handle Heartbeat timeout
   * @param [timer_id_t] timer_id
   * @param [uint64_t] arg2_user
   * @return void
   */
  void timer_nrf_heartbeat_timeout(timer_id_t timer_id, std::string arg2_user);

  /*
   * Handle NF registration timeout
   * @param [timer_id_t] timer_id
   * @param [uint64_t] arg2_user
   * @return void
   */
  void timer_nrf_registration_timeout(
      timer_id_t timer_id, std::string arg2_user);

  /*
   * Remove the promise
   * @param [uint32_t] pid: promise id
   * @return void
   */
  void remove_promise(const uint32_t id);

  /*
   * Generate an unique value for promise id
   * @param void
   * @return generated promise id
   */
  static uint64_t generate_promise_id() {
    return oai::utils::uint_uid_generator<uint64_t>::get_instance().get_uid();
  }

  /*
   * Generate an unique value for promise id and associate this generated id
   * with the promise itself
   * @param [const uint32_t] pid: promise id
   * @param [const boost::shared_ptr<boost::promise<nlohmann::json>>&] p:
   * promise
   * @return void
   */
  void store_promise(
      uint32_t& pid,
      const boost::shared_ptr<boost::promise<nlohmann::json>>& p);

  /*
   * Trigger the response from API server and remove the corresponding promise
   * @param [const uint32_t] pid: promise id
   * @param [const nlohmann::json&] json_data: result for the corresponding
   * promise
   * @return void
   */
  void trigger_process_response(
      const uint32_t pid, const nlohmann::json& json_data);

  /*
   * Release PDU sessions of a UE at the SMF and remove them from its context
   * @param [const std::shared_ptr<ue_context>&]uc: UE Context
   * @param [const std::vector<uint8_t>&]pdu_session_ids: PDU sessions to
   * release
   * @return void
   */
  void trigger_pdu_session_release(
      const std::shared_ptr<ue_context>& uc,
      const std::vector<uint8_t>& pdu_session_ids) const;

  /*
   * Send request to SBI task to trigger UP Deactivation of a PDU session
   * towards SMF
   * @param [const std::shared_ptr<ue_context>&]uc: UE Context
   * @return void
   */
  void trigger_pdu_session_up_deactivation(
      const std::shared_ptr<ue_context>& uc) const;

  /*
   * Send request to SBI task to trigger UP Activation of all PDU sessions
   * associated with an UE context towards SMF
   * @param [const std::shared_ptr<ue_context>&]uc: UE Context
   * @return true if activation success, otherwise return false
   */
  bool trigger_pdu_session_up_activation(
      const std::shared_ptr<ue_context>& uc) const;

  /*
   * Send request to SBI task to trigger UP Activation of a PDU session towards
   * SMF
   * @param [uint8_t]pdu_session_id: PDU Session ID
   * @param [const std::shared_ptr<ue_context>&]uc: UE Context
   * @param [bool*]sm_context_not_found: if not null, set to true when the SMF
   * answers 404 (it has no SM context for this PDU session)
   * @return true if activation success, otherwise return false
   */
  bool trigger_pdu_session_up_activation(
      uint8_t pdu_session_id, const std::shared_ptr<ue_context>& uc,
      bool* sm_context_not_found = nullptr) const;

  /*
   * Get the AMF's NF instance
   * @return NF instance in string format
   */
  std::string get_nf_instance() const;

  /*
   * Generate an AMFStatusChangeSubscribe ID
   * @param [void]
   * @return the generated reference
   */
  std::string generate_amf_status_change_sub_id_generator();

  /*
   * Store an AMF Status Change Subcription
   * @param [const std::string&] subscription_id: Subscription ID
   * @param [const std::shared_ptr<oai::_3gpp::model::SubscriptionData>&] sd: a
   * shared pointer stored information of the subscription
   * @return the generated reference
   */
  void add_amf_status_change_subscription(
      const std::string& subscription_id,
      const std::shared_ptr<oai::_3gpp::model::SubscriptionData>& sd);

  /*
   * Remove an AMF Status Change Subcription
   * @param [const std::string&] subscription_id: Subscription ID
   * @return true if success otherwise return false
   */
  bool remove_amf_status_change_subscription(
      const std::string& subscription_id);

  /*
   * Update an AMF Status Change Subcription
   * @param [const std::string&] subscription_id: Subscription ID
   * @param [const std::shared_ptr<oai::_3gpp::model::SubscriptionData>&] sd: a
   * shared pointer stored information of the subscription
   * @return true if success otherwise return false
   */

  bool update_amf_status_change_subscription(
      const std::string& subscription_id,
      const std::shared_ptr<oai::_3gpp::model::SubscriptionData>& sd);

  /*
   * Get a list of AMF Status Change Subscription URIs based on the GUAMI list
   * @param [const std::vector<oai::_3gpp::model::Guami>&] guamis: list of
   * GUAMIs
   * @return a vector of notification URIs
   */

  std::vector<std::string> get_amf_status_change_subscription_uris(
      const std::vector<oai::_3gpp::model::Guami>& guamis) const;

  /*
   * Perform AMF Status Change Notification to the subscribed NF instances
   * @param [const oai::_3gpp::model::StatusChange&] status_change: status
   * change information
   * @return void
   */
  void perform_amf_status_change_notification(
      const oai::_3gpp::model::StatusChange& status_change) const;
};

}  // namespace amf_application

#endif
