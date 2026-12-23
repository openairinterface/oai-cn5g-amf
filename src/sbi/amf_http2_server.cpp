/*
 * SPDX-License-Identifier: LicenseRef-CSSL-1.0
 */

#include "amf_http2_server.hpp"

#include <arpa/inet.h>

#include <boost/algorithm/string.hpp>
#include <boost/thread.hpp>
#include <boost/thread/future.hpp>
#include <nlohmann/json.hpp>

#include "3gpp_29.500.h"
#include "3gpp_conversions.hpp"
#include "amf.hpp"
#include "amf_config.hpp"
#include "amf_conversions.hpp"
#include "amf_sbi_helper.hpp"
#include "helper/sbi_helper.hpp"
#include "logger.hpp"
#include "output_wrapper.hpp"
#include "utils.hpp"
#include "PolicyUpdate.h"
#include "TerminationNotification.h"
#include "Helpers.h"

using namespace nghttp2::asio_http2;
using namespace nghttp2::asio_http2::server;
using namespace oai::_3gpp::model;
using namespace oai::_3gpp::model;
using namespace oai::common::sbi;
using namespace oai::amf::api;

extern std::unique_ptr<oai::config::amf_config> amf_cfg;
extern itti_mw* itti_inst;
extern amf_app* amf_app_inst;

//------------------------------------------------------------------------------
void amf_http2_server::start() {
  boost::system::error_code ec;

  boost::asio::ssl::context tls(boost::asio::ssl::context::sslv23);
  bool enable_tls = amf_cfg->enable_tls();

  if (enable_tls) {
    try {
      std::string key_file =
          amf_cfg->get_tls_config().get_cert_key_path() + "/oai_amf.key";
      std::string certificate_file =
          amf_cfg->get_tls_config().get_cert_certificate_path() +
          "/oai_amf.crt";
      tls.use_private_key_file(key_file, boost::asio::ssl::context::pem);
      tls.use_certificate_chain_file(certificate_file);
      configure_tls_context_easy(ec, tls);
    } catch (std::exception& e) {
      // TLS was explicitly configured but could not be
      // initialized (bad/missing key or certificate).
      // TODO: Silently downgrade to plaintext
      Logger::amf_server().warn(
          "TLS is enabled but initialization failed (%s), start the SBI server "
          "in plaintext",
          e.what());
      enable_tls = false;  // TODO: return;
    }
    // configure_tls_context_easy reports failures via the error_code.
    if (ec) {
      Logger::amf_server().warn(
          "TLS is enabled but context configuration failed (%s), start the SBI "
          "server in plaintext",
          ec.message().c_str());
      enable_tls = false;
      // TODO: return;
    }
  }

  Logger::amf_server().info("HTTP2 server being started");

  // N1N2MessageTransfer (URI:/ue-contexts/{ueContextId}/n1-n2-messages)
  // N1 Message Notify (URI:/ue-contexts/{ueContextId}/n1-message-notify)
  // N1N2MessageSubscribe (URI:
  // /ue-contexts/{ueContextId}/n1-n2-messages/subscription)
  // N1N2MessageUnSubscribe (URI:
  // /ue-contexts/{ueContextId}/n1-n2-messages/subscriptions/{subscriptionId})
  server.handle(
      amf_sbi_helper::AmfCommunicationServiceBase() +
          amf_sbi_helper::AmfCommPathUeContext,
      [&](const request& request, const response& res) {
        // OAuth2 access-token: validate the request
        if (!oai::amf::sbi::authorize_request(request, res)) return;
        auto body = std::make_shared<oai::amf::sbi::request_body_buffer>();
        request.on_data([&, body](const uint8_t* data, std::size_t len) {
          if (len > 0) {
            if (!body->append(data, len))
              return send_response(
                  res, oai::common::sbi::http_status_code::PAYLOAD_TOO_LARGE);
            return;
          }
          // Terminating callback: the full request body has been accumulated
          if (body->rejected()) return;
          const std::string& msg = body->body();
          if (!msg.empty()) {
            Logger::amf_server().debug(
                "Received message with URI: %s", request.uri().path);
            Logger::amf_server().debug("Message content \n %s", msg.c_str());

            try {
              // Get the ueContextId and method
              std::vector<std::string> split_result;
              boost::split(
                  split_result, request.uri().path, boost::is_any_of("/"));
              if (split_result.size() < 6) {
                Logger::amf_server().warn("Requested URL is not implemented");
                return send_response(
                    res, oai::common::sbi::http_status_code::NOT_IMPLEMENTED);
              }

              std::string ue_context_id = split_result[4];
              Logger::amf_server().info(
                  "ue_context_id %s", ue_context_id.c_str());

              if (split_result.size() ==
                  6) {  // N1N2MessageTransfer or N1 Message Notify

                // simple parser
                oai::utils::mime_parser sp = {};
                if (!sp.parse(msg)) {
                  return send_response(
                      res, oai::common::sbi::http_status_code::BAD_REQUEST);
                }

                std::unordered_map<std::string, oai::utils::mime_part> parts =
                    {};
                sp.get_mime_parts(parts);
                uint8_t size = parts.size();
                Logger::amf_server().debug("Number of MIME parts %d", size);

                // at least 2 parts for Json data and N1 (+ N2)
                if (size < 2) {
                  Logger::amf_server().debug(
                      "Bad request: should have at least 2 MIME parts");
                  return send_response(
                      res, oai::common::sbi::http_status_code::BAD_REQUEST);
                }

                for (auto it : parts) {
                  Logger::amf_server().debug(
                      "MIME part: %s (%d)", it.first.c_str(),
                      it.second.body.size());
                }

                std::string procedure = split_result[split_result.size() - 1];
                Logger::amf_server().info("Procedure %s", procedure.c_str());
                if (procedure.compare(
                        amf_sbi_helper::AmfCommPathN1N2Messages) == 0) {
                  this->n1_n2_message_transfer_handler(
                      ue_context_id, parts, res);
                }
                if (procedure.compare(
                        amf_sbi_helper::AmfCommPathN1MessageNotify) == 0) {
                  this->n1_message_notify_handler(ue_context_id, parts, res);
                }
              } else if (split_result.size() == 7) {
                std::string procedure = split_result[split_result.size() - 1];
                Logger::amf_server().info("Procedure %s", procedure.c_str());
                if (procedure.compare("subscriptions") == 0) {
                  // TODO:
                  UeN1N2InfoSubscriptionCreateData
                      ueN1N2InfoSubscriptionCreateData = {};
                  if (!oai::amf::sbi::parse_json_body(
                          msg, ueN1N2InfoSubscriptionCreateData)) {
                    return send_response(
                        res, oai::common::sbi::http_status_code::BAD_REQUEST);
                  }

                  this->n1_n2_message_subscribe_handler(
                      ue_context_id, ueN1N2InfoSubscriptionCreateData, res);
                }
              } else if (split_result.size() == 8) {
                std::string procedure = split_result[split_result.size() - 2];
                Logger::amf_server().info("Procedure %s", procedure.c_str());
                if (procedure.compare("subscriptions") == 0) {
                  std::string subscription_id = split_result[7];
                  Logger::amf_server().info(
                      "subscription_id %s", subscription_id.c_str());
                  this->n1_n2_message_unsubscribe_handler(
                      ue_context_id, subscription_id, res);
                }
              }
            } catch (nlohmann::json::exception& e) {
              Logger::amf_server().warn(
                  "Cannot parse the JSON data (error: %s)!", e.what());
              return send_response(
                  res, oai::common::sbi::http_status_code::BAD_REQUEST);
            } catch (std::exception& e) {
              Logger::amf_server().warn("Error: %s!", e.what());
              return send_response(
                  res,
                  oai::common::sbi::http_status_code::INTERNAL_SERVER_ERROR);
            }
          }
        });
      });

  // Event Exposure
  //
  // Registered for the collection *and* for the subtree beneath it. nghttp2
  // follows Go's ServeMux rules: a pattern without a trailing slash matches
  // only that exact path, so ".../subscriptions/1" reached no handler at all
  // and nghttp2 answered its own 404. The DELETE and PATCH branches below read
  // a subscription id out of the request path -- they were written for this
  // and were simply unreachable.
  auto event_exposure_handler = [&](const request& request,
                                    const response& res) {
    // OAuth2 access-token: validate the request
    if (!oai::amf::sbi::authorize_request(request, res)) return;
    auto body = std::make_shared<oai::amf::sbi::request_body_buffer>();
    request.on_data([&, body](const uint8_t* data, std::size_t len) {
      if (len > 0) {
        if (!body->append(data, len))
          return send_response(
              res, oai::common::sbi::http_status_code::PAYLOAD_TOO_LARGE);
        return;
      }
      // Terminating callback: the full request body has been accumulated
      if (body->rejected()) return;
      const std::string& msg = body->body();
      Logger::amf_server().debug(
          "Received message with URI: %s", request.uri().path);
      try {
        std::vector<std::string> split_result;
        boost::split(split_result, request.uri().path, boost::is_any_of("/"));
        if (request.method().compare("POST") == 0 && !msg.empty()) {
          if (split_result.size() != 4) {
            Logger::amf_server().warn("Requested URL is not implemented");
            return send_response(
                res, oai::common::sbi::http_status_code::NOT_IMPLEMENTED);
          }
          AmfCreateEventSubscription amfCreateEventSubscription;
          if (!oai::amf::sbi::parse_json_body(
                  msg, amfCreateEventSubscription)) {
            return send_response(
                res, oai::common::sbi::http_status_code::BAD_REQUEST);
          }
          this->create_event_subscription_handler(
              amfCreateEventSubscription, res);
        } else if (request.method().compare("DELETE") == 0) {
          if (split_result.size() != 5) {
            Logger::amf_server().warn("Requested URL is not implemented");
            return send_response(
                res, oai::common::sbi::http_status_code::NOT_IMPLEMENTED);
          }
          std::string subscriptionId = split_result[split_result.size() - 1];
          Logger::amf_server().debug(
              "Delete a subscription with ID %s", subscriptionId.c_str());
          if (m_amf_app->handle_event_exposure_delete(subscriptionId)) {
            send_response(res, oai::common::sbi::http_status_code::NO_CONTENT);
          } else {
            // Send response
            nlohmann::json json_data       = {};
            ProblemDetails problem_details = {};
            problem_details.setCause("SUBSCRIPTION_NOT_FOUND");
            to_json(json_data, problem_details);
            res.write_head(oai::common::sbi::http_status_code::NOT_FOUND);
            res.end(json_data.dump().c_str());
          }
        } else if (request.method().compare("PATCH") == 0) {
          if (split_result.size() != 5) {
            Logger::amf_server().warn("Requested URL is not implemented");
            return send_response(
                res, oai::common::sbi::http_status_code::NOT_IMPLEMENTED);
          }
          Logger::amf_server().warn(
              "Modify EvenExposureSubscription Not Implemented");
          return send_response(
              res, oai::common::sbi::http_status_code::NOT_IMPLEMENTED);
        } else {
          Logger::amf_server().warn(
              "Invalid request (error: Invalid Request Method)!");
          return send_response(
              res, oai::common::sbi::http_status_code::BAD_REQUEST);
        }
      } catch (std::exception& e) {
        Logger::amf_server().warn("Invalid request (error: %s)!", e.what());
        return send_response(
            res, oai::common::sbi::http_status_code::BAD_REQUEST);
      }
    });
  };

  const std::string event_exposure_path =
      amf_sbi_helper::AmfEventExposureServiceBase() +
      amf_sbi_helper::AmfEvtsPathSubscriptions;
  server.handle(event_exposure_path, event_exposure_handler);
  server.handle(event_exposure_path + "/", event_exposure_handler);

  // AMF configuration-related APIs
  server.handle(
      amf_sbi_helper::AmfConfigurationServiceBase() +
          amf_sbi_helper::AmfConfPathConfiguration,
      [&](const request& request, const response& res) {
        // OAuth2 access-token: validate the request
        if (!oai::amf::sbi::authorize_request(request, res)) return;
        auto body = std::make_shared<oai::amf::sbi::request_body_buffer>();
        request.on_data([&, body](const uint8_t* data, std::size_t len) {
          if (len > 0) {
            if (!body->append(data, len))
              return send_response(
                  res, oai::common::sbi::http_status_code::PAYLOAD_TOO_LARGE);
            return;
          }
          // Terminating callback: the full request body has been accumulated
          if (body->rejected()) return;
          const std::string& msg = body->body();
          Logger::amf_server().debug(
              "Received message with URI: %s", request.uri().path);
          try {
            if (request.method().compare("GET") == 0) {
              this->get_configuration_handler(res);
            }
            if (request.method().compare("PUT") == 0 && !msg.empty()) {
              nlohmann::json configuration_info = {};
              if (!oai::amf::sbi::parse_json_body(msg, configuration_info)) {
                return send_response(
                    res, oai::common::sbi::http_status_code::BAD_REQUEST);
              }
              this->update_configuration_handler(configuration_info, res);
            }
          } catch (nlohmann::json::exception& e) {
            Logger::amf_sbi().warn(
                "Can not parse the JSON data (error: %s)!", e.what());
            return send_response(
                res, oai::common::sbi::http_status_code::BAD_REQUEST);
          }
        });
      });

  // NonUEN2MessageTransfer: /non-ue-n2-messages/transfer
  server.handle(
      amf_sbi_helper::AmfCommunicationServiceBase() +
          amf_sbi_helper::AmfCommPathNonUeN1N2MessageTransfer,
      [&](const request& request, const response& res) {
        // OAuth2 access-token: validate the request
        if (!oai::amf::sbi::authorize_request(request, res)) return;
        auto body = std::make_shared<oai::amf::sbi::request_body_buffer>();
        request.on_data([&, body](const uint8_t* data, std::size_t len) {
          if (len > 0) {
            if (!body->append(data, len))
              return send_response(
                  res, oai::common::sbi::http_status_code::PAYLOAD_TOO_LARGE);
            return;
          }
          // Terminating callback: the full request body has been accumulated
          if (body->rejected()) return;
          const std::string& msg = body->body();
          if (!msg.empty()) {
            Logger::amf_server().debug(
                "Received message with URI: %s", request.uri().path);
            Logger::amf_server().debug("");
            Logger::amf_server().info(
                "Received NonUEN2MessageTransfer Request");
            Logger::amf_server().debug("Message content \n %s", msg.c_str());

            // simple parser
            oai::utils::mime_parser sp = {};
            if (!sp.parse(msg)) {
              return send_response(
                  res, oai::common::sbi::http_status_code::BAD_REQUEST);
            }

            std::unordered_map<std::string, oai::utils::mime_part> parts = {};
            sp.get_mime_parts(parts);
            uint8_t size = parts.size();
            Logger::amf_server().debug("Number of MIME parts %d", size);

            // at least 2 parts for Json data and N2
            if (size < 2) {
              Logger::amf_server().debug(
                  "Bad request: should have at least 2 MIME parts");
              return send_response(
                  res, oai::common::sbi::http_status_code::BAD_REQUEST);
            }

            for (auto it : parts) {
              Logger::amf_server().debug(
                  "MIME part: %s (%d)", it.first.c_str(),
                  it.second.body.size());
            }

            nlohmann::json response_json = {};
            response_json["cause"] = non_ue_n2_message_transfer_cause_e2str
                [NON_UE_N2_TRANSFER_INITIATED];
            auto code = oai::common::sbi::http_status_code::OK;

            oai::_3gpp::model::N2InformationTransferReqData
                n2InformationTransferReqData = {};

            try {
              nlohmann::json::parse(
                  parts[oai::utils::JSON_CONTENT_ID_MIME].body.c_str())
                  .get_to(n2InformationTransferReqData);

            } catch (nlohmann::json::exception& e) {
              Logger::amf_server().warn(
                  "Cannot parse the JSON data (error: %s)!", e.what());
              return send_response(
                  res, oai::common::sbi::http_status_code::BAD_REQUEST);
            } catch (std::exception& e) {
              Logger::amf_server().warn("Error: %s!", e.what());
              return send_response(
                  res,
                  oai::common::sbi::http_status_code::INTERNAL_SERVER_ERROR);
            }

            std::string n2_content_id = {};

            if ((n2InformationTransferReqData.getN2Information()
                     .getN2InformationClass()
                     .getEnumValue() !=
                 N2InformationClass_anyOf::eN2InformationClass_anyOf::NRPPA) or
                (!n2InformationTransferReqData.getN2Information()
                      .nrppaInfoIsSet())) {
              // TODO: Only support NRPPA for now
              response_json["cause"] =
                  n1_n2_message_transfer_cause_e2str[N1_MSG_NOT_TRANSFERRED];
              // Send response to the NF Service Consumer (e.g., SMF)
              return send_response(
                  res, oai::common::sbi::http_status_code::BAD_REQUEST);
            } else {
              n2_content_id = n2InformationTransferReqData.getN2Information()
                                  .getNrppaInfo()
                                  .getNrppaPdu()
                                  .getNgapData()
                                  .getContentId();
              Logger::amf_server().debug(
                  "n2_content_id: %s", n2_content_id.c_str());
            }

            // Check whether N2 Content Id is valid with MIME part
            if (parts.count(n2_content_id) == 0 ||
                parts[n2_content_id].body.size() == 0) {
              Logger::amf_server().error("Missing NRPPa PDU MIME part");
              return send_response(
                  res, oai::common::sbi::http_status_code::BAD_REQUEST);
            }

            // Get NRPPA PDU
            bstring nrppa_pdu = nullptr;
            amf_conv::msg_str_2_msg_hex(parts[n2_content_id].body, nrppa_pdu);
            if (nrppa_pdu == nullptr) {
              Logger::amf_server().error(
                  "Cannot convert the NRPPa PDU MIME part");
              return send_response(
                  res, oai::common::sbi::http_status_code::BAD_REQUEST);
            }
            // Get Routing ID
            bstring routing_id = nullptr;
            amf_conv::string_to_bstring(
                n2InformationTransferReqData.getN2Information()
                    .getNrppaInfo()
                    .getNfId(),
                routing_id);

            // Create ITTI message to send to task APP to further process
            auto itti_msg =
                std::make_shared<itti_non_ue_n2_message_transfer_request>(
                    AMF_SERVER, TASK_AMF_APP);
            itti_msg->nrppa_pdu        = bstrcpy(nrppa_pdu);
            itti_msg->is_nrppa_pdu_set = true;
            itti_msg->routing_id       = bstrcpy(routing_id);
            itti_msg->global_ran_node_list =
                n2InformationTransferReqData.getGlobalRanNodeList();

            int ret = itti_inst->send_msg(itti_msg);
            if (0 != ret) {
              Logger::amf_server().error(
                  "Could not send ITTI message %s to task TASK_AMF_N2",
                  itti_msg->get_msg_name());
            }

            // Send reply
            res.write_head(code);
            res.end(response_json.dump().c_str());

            oai::utils::utils::bdestroy_wrapper(&nrppa_pdu);
          }
        });
      });

  // NonUeN2InfoSubscribe: /non-ue-n2-messages/subscriptions
  // NonUeN2InfoUnSubscribe:
  // /non-ue-n2-messages/subscriptions/{n2NotifySubscriptionId}:
  server.handle(
      amf_sbi_helper::AmfCommunicationServiceBase() +
          amf_sbi_helper::AmfCommPathNonUeN1N2MessageSubscriptions,
      [&](const request& request, const response& res) {
        // OAuth2 access-token: validate the request
        if (!oai::amf::sbi::authorize_request(request, res)) return;
        auto body = std::make_shared<oai::amf::sbi::request_body_buffer>();
        request.on_data([&, body](const uint8_t* data, std::size_t len) {
          if (len > 0) {
            if (!body->append(data, len))
              return send_response(
                  res, oai::common::sbi::http_status_code::PAYLOAD_TOO_LARGE);
            return;
          }
          // Terminating callback: the full request body has been accumulated
          if (body->rejected()) return;
          const std::string& msg = body->body();
          try {
            std::vector<std::string> split_result;
            boost::split(
                split_result, request.uri().path, boost::is_any_of("/"));

            if (split_result.size() < 5) {
              Logger::amf_server().warn("Requested URL is not implemented");
              return send_response(
                  res, oai::common::sbi::http_status_code::NOT_IMPLEMENTED);
            }

            // NonUeN2InfoSubscribe
            if (request.method().compare("POST") == 0 && !msg.empty() &&
                (split_result.size() == 5)) {
              NonUeN2InfoSubscriptionCreateData createData = {};
              if (!oai::amf::sbi::parse_json_body(msg, createData)) {
                return send_response(
                    res, oai::common::sbi::http_status_code::BAD_REQUEST);
              }
              this->non_ue_n2_info_subscribe_handler(createData, res);
            } else if (
                request.method().compare("DELETE") == 0 &&
                (split_result.size() == 6)) {  // NonUeN2InfoUnSubscribe
              std::string subscription_id =
                  split_result[split_result.size() - 1];
              Logger::amf_server().info(
                  "n2NotifySubscriptionId %s", subscription_id.c_str());
              this->non_ue_n2_info_unsubscribe_handler(subscription_id, res);
            } else {
              Logger::amf_server().warn(
                  "Invalid request (error: Invalid Request Method)!");
              return send_response(
                  res, oai::common::sbi::http_status_code::BAD_REQUEST);
            }
          } catch (std::exception& e) {
            Logger::amf_server().warn("Invalid request (error: %s)!", e.what());
            return send_response(
                res, oai::common::sbi::http_status_code::BAD_REQUEST);
          }
        });
      });

  // AMFStatusChangeSubscribe
  // /subscriptions:
  server.handle(
      amf_sbi_helper::AmfCommunicationServiceBase() +
          amf_sbi_helper::AmfCommPathSubscriptions,
      [&](const request& request, const response& res) {
        // OAuth2 access-token: validate the request
        if (!oai::amf::sbi::authorize_request(request, res)) return;
        auto body = std::make_shared<oai::amf::sbi::request_body_buffer>();
        request.on_data([&, body](const uint8_t* data, std::size_t len) {
          if (len > 0) {
            if (!body->append(data, len))
              return send_response(
                  res, oai::common::sbi::http_status_code::PAYLOAD_TOO_LARGE);
            return;
          }
          // Terminating callback: the full request body has been accumulated
          if (body->rejected()) return;
          const std::string& msg = body->body();
          try {
            std::vector<std::string> split_result;
            boost::split(
                split_result, request.uri().path, boost::is_any_of("/"));

            if (split_result.size() < 5) {
              Logger::amf_server().warn("Requested URL is not implemented");
              return send_response(
                  res, oai::common::sbi::http_status_code::NOT_IMPLEMENTED);
            }

            // AMFStatusChangeSubscribe
            if (request.method().compare("POST") == 0 && !msg.empty() &&
                (split_result.size() == 5)) {
              SubscriptionData subscription_data = {};
              if (!oai::amf::sbi::parse_json_body(msg, subscription_data)) {
                return send_response(
                    res, oai::common::sbi::http_status_code::BAD_REQUEST);
              }
              this->amf_status_change_subscribe_handler(subscription_data, res);
            } else if (
                request.method().compare("DELETE") == 0 &&
                (split_result.size() == 6)) {  // AMFStatusChangeUnSubscribe
              std::string subscription_id =
                  split_result[split_result.size() - 1];
              Logger::amf_server().info(
                  " AMF Status Change Subscription Id %s",
                  subscription_id.c_str());

              this->amf_status_change_unsubscribe_handler(subscription_id, res);
            } else if (
                request.method().compare("PUT") == 0 &&
                (split_result.size() == 6)) {  // AMFStatusChangeSubscribeModify
              std::string subscription_id =
                  split_result[split_result.size() - 1];
              Logger::amf_server().info(
                  " AMF Status Change Subscription Id %s",
                  subscription_id.c_str());

              SubscriptionData subscription_data = {};
              if (!oai::amf::sbi::parse_json_body(msg, subscription_data)) {
                return send_response(
                    res, oai::common::sbi::http_status_code::BAD_REQUEST);
              }
              this->amf_status_change_subscribe_modify_handler(
                  subscription_id, subscription_data, res);
            } else {
              Logger::amf_server().warn(
                  "Invalid request (error: Invalid Request Method)!");
              return send_response(
                  res, oai::common::sbi::http_status_code::BAD_REQUEST);
            }
          } catch (std::exception& e) {
            Logger::amf_server().warn("Invalid request (error: %s)!", e.what());
            return send_response(
                res, oai::common::sbi::http_status_code::BAD_REQUEST);
          }
        });
      });

  // NF Status Notify (URL:
  // /namf-status-notify/pdu-session-release/callback/:ueContextId/:pduSessionId)
  server.handle(
      amf_sbi_helper::AmfStatusNotifyServiceBase() +
          amf_sbi_helper::AmfStatusNotifPathPduSessionRelease,
      [&](const request& request, const response& res) {
        // OAuth2 access-token: validate the request
        if (!oai::amf::sbi::authorize_request(request, res)) return;
        auto body = std::make_shared<oai::amf::sbi::request_body_buffer>();
        request.on_data([&, body](const uint8_t* data, std::size_t len) {
          if (len > 0) {
            if (!body->append(data, len))
              return send_response(
                  res, oai::common::sbi::http_status_code::PAYLOAD_TOO_LARGE);
            return;
          }
          // Terminating callback: the full request body has been accumulated
          if (body->rejected()) return;
          const std::string& msg = body->body();
          try {
            std::vector<std::string> split_result;
            boost::split(
                split_result, request.uri().path, boost::is_any_of("/"));
            if (request.method().compare("POST") == 0 && !msg.empty()) {
              if (split_result.size() != 7) {
                Logger::amf_server().warn("Requested URL is not implemented");
                return send_response(
                    res, oai::common::sbi::http_status_code::NOT_IMPLEMENTED);
              }

              std::string ue_context_id = split_result[split_result.size() - 2];
              Logger::amf_server().info(
                  "ue_context_id %s", ue_context_id.c_str());

              std::string pdu_session_id_str =
                  split_result[split_result.size() - 1];
              Logger::amf_server().info(
                  "pdu_session_id %s", pdu_session_id_str.c_str());

              uint8_t pdu_session_id = 0;
              if (!oai::utils::conv::string_to_int8(
                      pdu_session_id_str, pdu_session_id)) {
                Logger::amf_server().debug("Invalid PDU Session ID value");
                return send_response(
                    res, oai::common::sbi::http_status_code::BAD_REQUEST);
              }

              SmContextStatusNotification statusNotification = {};
              if (!oai::amf::sbi::parse_json_body(msg, statusNotification)) {
                return send_response(
                    res, oai::common::sbi::http_status_code::BAD_REQUEST);
              }
              this->status_notify_handler(
                  ue_context_id, pdu_session_id, statusNotification, res);
            } else {
              Logger::amf_server().warn(
                  "Invalid request (error: Invalid Request Method)!");
              return send_response(
                  res, oai::common::sbi::http_status_code::BAD_REQUEST);
            }
          } catch (std::exception& e) {
            Logger::amf_server().warn("Invalid request (error: %s)!", e.what());
            return send_response(
                res, oai::common::sbi::http_status_code::BAD_REQUEST);
          }
        });
      });

  // AM Policy Assocition Notification
  // http:://amf_ipaddr:port/namf-callback/v1/:ueId/PolicyUpdateNotification/update
  // http:://amf_ipaddr:port/namf-callback/v1/:ueId/PolicyUpdateNotification/terminate
  server.handle(
      amf_sbi_helper::AmfCallbackBase() +
          amf_sbi_helper::AmfCallbackPathPolicyUpdateNotification,
      [&](const request& request, const response& res) {
        // OAuth2 access-token: validate the request
        if (!oai::amf::sbi::authorize_request(request, res)) return;
        auto body = std::make_shared<oai::amf::sbi::request_body_buffer>();
        request.on_data([&, body](const uint8_t* data, std::size_t len) {
          if (len > 0) {
            if (!body->append(data, len))
              return send_response(
                  res, oai::common::sbi::http_status_code::PAYLOAD_TOO_LARGE);
            return;
          }
          // Terminating callback: the full request body has been accumulated
          if (body->rejected()) return;
          const std::string& msg = body->body();
          try {
            std::vector<std::string> split_result;
            boost::split(
                split_result, request.uri().path, boost::is_any_of("/"));
            if (request.method().compare("POST") == 0 && !msg.empty()) {
              if (split_result.size() != 7) {
                Logger::amf_server().warn("Requested URL is not implemented");
                return send_response(
                    res, oai::common::sbi::http_status_code::NOT_IMPLEMENTED);
              }

              std::string ue_context_id = split_result[split_result.size() - 3];
              std::string action        = split_result[split_result.size() - 1];

              Logger::amf_server().info(
                  "ue_context_id %s", ue_context_id.c_str());

              if (boost::iequals(
                      action, "update")) {  // policyUpdateNotification
                oai::_3gpp::model::PolicyUpdate policy_update = {};
                if (!oai::amf::sbi::parse_json_body(msg, policy_update)) {
                  return send_response(
                      res, oai::common::sbi::http_status_code::BAD_REQUEST);
                }
                this->update_policy_notification_handler(
                    ue_context_id, policy_update, res);
              } else if (
                  boost::iequals(
                      action,
                      "terminate")) {  // policyAssocitionTerminationRequestNotification
                oai::_3gpp::model::TerminationNotification
                    termination_notification = {};
                if (!oai::amf::sbi::parse_json_body(
                        msg, termination_notification)) {
                  return send_response(
                      res, oai::common::sbi::http_status_code::BAD_REQUEST);
                }
                this->terminate_policy_notification_handler(
                    ue_context_id, termination_notification, res);
              } else {
                res.write_head(http_status_code::BAD_REQUEST);
                res.end();
                return;
              }

            } else {
              Logger::amf_server().warn(
                  "Invalid request (error: Invalid Request Method)!");
              return send_response(
                  res, oai::common::sbi::http_status_code::BAD_REQUEST);
            }
          } catch (std::exception& e) {
            Logger::amf_server().warn("Invalid request (error: %s)!", e.what());
            return send_response(
                res, oai::common::sbi::http_status_code::BAD_REQUEST);
          }
        });
      });

  // Nudm_SDM_Notification callback
  // http://<amf>:<port>/namf-callback/v1/<supi>/nudm-sdm-notification
  server.handle(
      amf_sbi_helper::AmfCallbackBase() +
          amf_sbi_helper::AmfCallbackPathNudmSdmNotification,
      [&](const request& request, const response& res) {
        // OAuth2 access-token: validate the request
        if (!oai::amf::sbi::authorize_request(request, res)) return;
        auto body = std::make_shared<oai::amf::sbi::request_body_buffer>();
        request.on_data([&, body](const uint8_t* data, std::size_t len) {
          if (len > 0) {
            if (!body->append(data, len))
              return send_response(
                  res, oai::common::sbi::http_status_code::PAYLOAD_TOO_LARGE);
            return;
          }
          // Terminating callback: the full request body has been accumulated
          if (body->rejected()) return;
          const std::string& msg = body->body();
          try {
            std::vector<std::string> split_result;
            boost::split(
                split_result, request.uri().path, boost::is_any_of("/"));
            if (request.method().compare("POST") == 0 && !msg.empty()) {
              // URL: /namf-callback/v1/<supi>/nudm-sdm-notification
              // split_result[size-2] == <supi>
              if (split_result.size() < 2) {
                Logger::amf_server().warn("Requested URL is not implemented");
                return send_response(
                    res, oai::common::sbi::http_status_code::NOT_IMPLEMENTED);
              }
              std::string supi = split_result[split_result.size() - 2];
              oai::_3gpp::model::ModificationNotification notification = {};
              if (!oai::amf::sbi::parse_json_body(msg, notification)) {
                return send_response(
                    res, oai::common::sbi::http_status_code::BAD_REQUEST);
              }
              this->nudm_sdm_notification_handler(supi, notification, res);
            } else {
              Logger::amf_server().warn(
                  "Invalid request (error: Invalid Request Method or empty "
                  "body)!");
              return send_response(
                  res, oai::common::sbi::http_status_code::BAD_REQUEST);
            }
          } catch (std::exception& e) {
            Logger::amf_server().warn("Invalid request (error: %s)!", e.what());
            return send_response(
                res, oai::common::sbi::http_status_code::BAD_REQUEST);
          }
        });
      });

  // AMF Mobile Terminated Service
  //  /ue-contexts/{ueContextId}
  server.handle(
      amf_sbi_helper::AmfMTBase() + amf_sbi_helper::AmfMTPathDomainSelection,
      [&](const request& request, const response& res) {
        // OAuth2 access-token: validate the request
        if (!oai::amf::sbi::authorize_request(request, res)) return;
        auto body = std::make_shared<oai::amf::sbi::request_body_buffer>();
        request.on_data([&, body](const uint8_t* data, std::size_t len) {
          if (len > 0) {
            if (!body->append(data, len))
              return send_response(
                  res, oai::common::sbi::http_status_code::PAYLOAD_TOO_LARGE);
            return;
          }
          // Terminating callback: the full request body has been accumulated
          if (body->rejected()) return;
          Logger::amf_server().debug(
              "Received message with URI: %s", request.uri().path);
          try {
            // Get the ueContextId and method
            std::vector<std::string> split_result;
            boost::split(
                split_result, request.uri().path, boost::is_any_of("/"));
            if (request.method().compare("GET") == 0) {
              if (split_result.size() != 6) {
                Logger::amf_server().warn("Requested URL is not implemented");
                return send_response(
                    res, oai::common::sbi::http_status_code::NOT_IMPLEMENTED);
              }

              std::string ue_context_id = split_result[split_result.size() - 1];

              Logger::amf_server().info(
                  "ue_context_id %s", ue_context_id.c_str());

              // Parse query parameters
              std::map<std::string, std::string> query_parameters;
              amf_sbi_helper::parse_query(
                  request.uri().raw_query, query_parameters);

              oai::_3gpp::model::UeContextInfoClass ue_context_info_class = {};
              // Query parameters
              // info-class: Mandatory
              if (auto search = query_parameters.find("info-class");
                  search != query_parameters.end()) {
                oai::_3gpp::model::helpers::fromStringValue(
                    search->second, ue_context_info_class);
              } else {
                return send_response(
                    res, oai::common::sbi::http_status_code::BAD_REQUEST);
              }
              // TODO: supported-features
              // TODO: old-guami

              this->provide_domain_selection_info_handler(
                  ue_context_id, ue_context_info_class, res);
            }

          } catch (nlohmann::json::exception& e) {
            Logger::amf_sbi().warn(
                "Can not parse the JSON data (error: %s)!", e.what());
            return send_response(
                res, oai::common::sbi::http_status_code::BAD_REQUEST);
          } catch (std::exception& e) {
            Logger::amf_sbi().warn(
                "Can not parse the query parameters (error: %s)!", e.what());
            return send_response(
                res, oai::common::sbi::http_status_code::BAD_REQUEST);
          }
        });
      });

  // AMF Location Service
  //  /{ueContextId}/provide-loc-info
  server.handle(
      amf_sbi_helper::AmfLocationServiceBase() +
          amf_sbi_helper::AmflocPathUeContextIdProvideLocInfo,
      [&](const request& request, const response& res) {
        // OAuth2 access-token: validate the request
        if (!oai::amf::sbi::authorize_request(request, res)) return;
        auto body = std::make_shared<oai::amf::sbi::request_body_buffer>();
        request.on_data([&, body](const uint8_t* data, std::size_t len) {
          if (len > 0) {
            if (!body->append(data, len))
              return send_response(
                  res, oai::common::sbi::http_status_code::PAYLOAD_TOO_LARGE);
            return;
          }
          // Terminating callback: the full request body has been accumulated
          if (body->rejected()) return;
          const std::string& msg = body->body();
          Logger::amf_server().debug(
              "Received message with URI: %s", request.uri().path);
          try {
            // Get the ueContextId and method
            std::vector<std::string> split_result;
            boost::split(
                split_result, request.uri().path, boost::is_any_of("/"));
            if (request.method().compare("POST") == 0 && !msg.empty()) {
              if (split_result.size() != 6) {
                Logger::amf_server().warn("Requested URL is not implemented");
                return send_response(
                    res, oai::common::sbi::http_status_code::NOT_IMPLEMENTED);
              }

              std::string ue_context_id = split_result[split_result.size() - 2];

              Logger::amf_server().info(
                  "ue_context_id %s", ue_context_id.c_str());

              oai::_3gpp::model::RequestLocInfo request_loc_info = {};
              if (!oai::amf::sbi::parse_json_body(msg, request_loc_info)) {
                return send_response(
                    res, oai::common::sbi::http_status_code::BAD_REQUEST);
              }

              this->provide_location_info_handler(
                  ue_context_id, request_loc_info, res);
            }

          } catch (nlohmann::json::exception& e) {
            Logger::amf_sbi().warn(
                "Can not parse the JSON data (error: %s)!", e.what());
            return send_response(
                res, oai::common::sbi::http_status_code::BAD_REQUEST);
          }
        });
      });

  running_server = true;

  if (enable_tls) {
    server.listen_and_serve(ec, tls, m_address, std::to_string(m_port));
  } else {
    server.listen_and_serve(ec, m_address, std::to_string(m_port));
  }

  Logger::amf_server().debug("HTTP2 server status: %s", ec.message());

  running_server = false;
  Logger::amf_server().info("HTTP2 server fully stopped");
}

//------------------------------------------------------------------------------
void amf_http2_server::create_event_subscription_handler(
    const AmfCreateEventSubscription& amfCreateEventSubscription,
    const response& res) {
  Logger::amf_server().info("Received AmfCreateEventSubscription Request");

  header_map h;
  event_exposure_msg event_exposure = {};
  xgpp_conv::amf_event_subscription_from_openapi(
      amfCreateEventSubscription, event_exposure);

  std::shared_ptr<itti_sbi_event_exposure_request> itti_msg =
      std::make_shared<itti_sbi_event_exposure_request>(
          AMF_SERVER, TASK_AMF_APP);
  itti_msg->event_exposure = event_exposure;

  evsub_id_t sub_id = m_amf_app->handle_event_exposure_subscription(itti_msg);

  nlohmann::json json_data = {};
  to_json(
      json_data["subscription"], amfCreateEventSubscription.getSubscription());

  if (sub_id != -1) {
    char sbi_addr_str[INET_ADDRSTRLEN] = {};
    inet_ntop(AF_INET, &amf_cfg->sbi.addr4, sbi_addr_str, sizeof(sbi_addr_str));
    // The same URI the HTTP/1.1 server returns. This repeated the service name
    // where the collection name belongs, giving
    //   host:port/namf-evts/v1/namf-evts/1
    std::string location = "http://" + std::string(sbi_addr_str) + ":" +
                           std::to_string(amf_cfg->sbi.port) +
                           amf_sbi_helper::AmfEventExposureServiceBase() +
                           amf_sbi_helper::AmfEvtsPathSubscriptions + "/" +
                           std::to_string(sub_id);

    json_data["subscriptionId"] = location;
    h.insert(std::make_pair<std::string, header_value>(
        "Location", {location, false}));
  }

  h.insert(std::make_pair<std::string, header_value>(
      "Content-Type", {"application/json", false}));
  res.write_head(oai::common::sbi::http_status_code::CREATED, h);
  res.end(json_data.dump().c_str());
}

//------------------------------------------------------------------------------
void amf_http2_server::n1_n2_message_transfer_handler(
    const std::string& ueContextId,
    std::unordered_map<std::string, oai::utils::mime_part>& parts,
    const response& res) {
  Logger::amf_server().debug(
      "Receive N1N2MessageTransfer Request, handling...");

  nlohmann::json response_json = {};
  response_json["cause"] =
      n1_n2_message_transfer_cause_e2str[N1_N2_TRANSFER_INITIATED];
  uint32_t code = oai::common::sbi::http_status_code::OK;

  std::string supi = ueContextId;

  N1N2MessageTransferReqData n1N2MessageTransferReqData = {};
  if (parts.count(oai::utils::JSON_CONTENT_ID_MIME) == 0 ||
      !oai::amf::sbi::parse_json_body(
          parts[oai::utils::JSON_CONTENT_ID_MIME].body,
          n1N2MessageTransferReqData)) {
    return send_response(res, oai::common::sbi::http_status_code::BAD_REQUEST);
  }

  bool request_valid = true;
  bstring n1sm       = nullptr;
  bstring n2sm       = nullptr;
  bstring nrppa_pdu  = nullptr;
  bstring routing_id = nullptr;

  auto itti_msg = std::make_shared<itti_n1n2_message_transfer_request>(
      AMF_SERVER, TASK_AMF_APP);  // TODO: May not be used
  itti_msg->supi = ueContextId;
  Logger::amf_server().debug("SUPI %s", ueContextId.c_str());

  if (n1N2MessageTransferReqData.n2InfoContainerIsSet()) {
    // N2 Container Present
    Logger::amf_server().debug("N2InfoContainer is present, handling...");

    std::string n2_content_id = {};
    std::string ngap_type     = {};

    // Check N2 Information Class
    switch (n1N2MessageTransferReqData.getN2InfoContainer()
                .getN2InformationClass()
                .getEnumValue()) {
      case N2InformationClass_anyOf::eN2InformationClass_anyOf::SM: {
        Logger::amf_server().debug("N2 Information Class: SM");

        // Validate Content ID
        n2_content_id = n1N2MessageTransferReqData.getN2InfoContainer()
                            .getSmInfo()
                            .getN2InfoContent()
                            .getNgapData()
                            .getContentId();
        Logger::amf_server().debug("n2_content_id: %s", n2_content_id.c_str());
        // Check whether N2 Content Id is valid with MIME part
        if (parts.count(n2_content_id) == 0 ||
            parts[n2_content_id].body.size() == 0) {
          Logger::amf_server().error("Missing n2sm MIME part");
          code = oai::common::sbi::http_status_code::BAD_REQUEST;
          response_json["cause"] =
              n1_n2_message_transfer_cause_e2str[N1_MSG_NOT_TRANSFERRED];

          res.write_head(code);
          res.end(response_json.dump().c_str());

          return;
        }

        // NGAP IE Type
        nlohmann::json ngap_ie_type_json = {};
        to_json(
            ngap_ie_type_json, n1N2MessageTransferReqData.getN2InfoContainer()
                                   .getSmInfo()
                                   .getN2InfoContent()
                                   .getNgapIeType()
                                   .getValue());
        ngap_type = ngap_ie_type_json.get<std::string>();
        Logger::amf_server().debug("NGAP IE Type: %s", ngap_type.c_str());
        // Set NGAP type
        itti_msg->n2sm_info_type = ngap_type;

        Logger::amf_server().debug(
            "Key for PDU Session Context: SUPI (%s)", supi.c_str());
        std::shared_ptr<pdu_session_context> psc = {};

        if (!amf_app_inst->get_pdu_session_context(
                supi, (uint8_t) n1N2MessageTransferReqData.getPduSessionId(),
                psc)) {
          res.write_head(code);
          res.end(response_json.dump().c_str());
          return;
        }

        amf_conv::msg_str_2_msg_hex(parts[n2_content_id].body, n2sm);
        // Verify the content after the conversion
        if (n2sm == nullptr) {
          Logger::amf_server().error("Cannot convert the N2 SM MIME part");
          request_valid = false;
          break;
        }
        // Store N2 SM in PDU Session Context
        psc->n2sm              = bstrcpy(n2sm);
        psc->is_n2sm_available = true;

        itti_msg->n2sm           = bstrcpy(n2sm);
        itti_msg->is_n2sm_set    = true;
        itti_msg->n2sm_info_type = ngap_type;

        itti_msg->pdu_session_id =
            (uint8_t) n1N2MessageTransferReqData.getPduSessionId();

      } break;

      case N2InformationClass_anyOf::eN2InformationClass_anyOf::NRPPA: {
        Logger::amf_server().debug("N2 Information Class: NRPPA");
        n2_content_id = n1N2MessageTransferReqData.getN2InfoContainer()
                            .getNrppaInfo()
                            .getNrppaPdu()
                            .getNgapData()
                            .getContentId();
        Logger::amf_server().debug("N2 Content Id: %s", n2_content_id.c_str());

        // Check whether N2 Content Id is valid with MIME part
        if (parts.count(n2_content_id) == 0 ||
            parts[n2_content_id].body.size() == 0) {
          Logger::amf_server().error("Missing n2sm MIME part");
          code = oai::common::sbi::http_status_code::BAD_REQUEST;
          response_json["cause"] =
              n1_n2_message_transfer_cause_e2str[N1_MSG_NOT_TRANSFERRED];

          res.write_head(code);
          res.end(response_json.dump().c_str());
          return;
        }

        // NGAP IE Type
        nlohmann::json ngap_ie_type_json = {};
        to_json(
            ngap_ie_type_json, n1N2MessageTransferReqData.getN2InfoContainer()
                                   .getNrppaInfo()
                                   .getNrppaPdu()
                                   .getNgapIeType()
                                   .getValue());
        ngap_type = ngap_ie_type_json.get<std::string>();
        Logger::amf_server().debug("NGAP IE Type: %s", ngap_type.c_str());
        // Set NGAP type
        itti_msg->n2sm_info_type = ngap_type;

        // NRPPA PDU
        amf_conv::msg_str_2_msg_hex(parts[n2_content_id].body, nrppa_pdu);
        // Verify the content after the conversion
        if (nrppa_pdu == nullptr) {
          Logger::amf_server().error("Cannot convert the NRPPa PDU MIME part");
          request_valid = false;
          break;
        }
        amf_conv::string_to_bstring(
            n1N2MessageTransferReqData.getN2InfoContainer()
                .getNrppaInfo()
                .getNfId(),
            routing_id);
        itti_msg->nrppa_pdu        = bstrcpy(nrppa_pdu);
        itti_msg->routing_id       = bstrcpy(routing_id);
        itti_msg->is_nrppa_pdu_set = true;

      } break;

      default: {
        res.write_head(oai::common::sbi::http_status_code::BAD_REQUEST);
        res.end(
            "N1N2MessageCollectionDocumentApiImpl::n1_n2_message_transfer API "
            "(Unsupported N2 Message Class)");
        return;
      }
    }
  }

  if (n1N2MessageTransferReqData.n1MessageContainerIsSet()) {
    Logger::amf_server().debug("N1MessageContainer is present, handling...");

    switch (n1N2MessageTransferReqData.getN1MessageContainer()
                .getN1MessageClass()
                .getEnumValue()) {
      case N1MessageClass_anyOf::eN1MessageClass_anyOf::SM: {
        // N1 SM Container Present
        Logger::amf_server().debug(
            "Key for PDU Session Context: SUPI (%s)", supi.c_str());
        std::shared_ptr<pdu_session_context> psc = {};
        if (!amf_app_inst->get_pdu_session_context(
                supi, (uint8_t) n1N2MessageTransferReqData.getPduSessionId(),
                psc)) {
          res.write_head(code);
          res.end(response_json.dump().c_str());
          return;
        }

        std::string n1_content_id =
            n1N2MessageTransferReqData.getN1MessageContainer()
                .getN1MessageContent()
                .getContentId();
        Logger::amf_server().debug("N1 Content Id: %s", n1_content_id.c_str());

        if (parts.count(n1_content_id) == 0 ||
            parts[n1_content_id].body.size() == 0) {
          Logger::amf_server().error("Missing n1sm MIME part");
          code = oai::common::sbi::http_status_code::BAD_REQUEST;
          response_json["cause"] =
              n1_n2_message_transfer_cause_e2str[N1_MSG_NOT_TRANSFERRED];
          res.write_head(code);
          res.end(response_json.dump().c_str());
          return;
        }

        amf_conv::msg_str_2_msg_hex(
            parts[n1_content_id].body.substr(
                0, parts[n1_content_id].body.length()),
            n1sm);
        // Verify the content after the conversion
        if (n1sm == nullptr) {
          Logger::amf_server().error("Cannot convert the N1 SM MIME part");
          request_valid = false;
          break;
        }
        oai::utils::output_wrapper::print_buffer(
            "amf_server", "Received N1 SM", (uint8_t*) bdata(n1sm),
            blength(n1sm));
        // Store N1 SM in PDU Session Context
        psc->n1sm              = bstrcpy(n1sm);
        psc->is_n1sm_available = true;

        itti_msg->n1sm        = bstrcpy(n1sm);
        itti_msg->is_n1sm_set = true;
        itti_msg->pdu_session_id =
            (uint8_t) n1N2MessageTransferReqData.getPduSessionId();

      } break;

      case N1MessageClass_anyOf::eN1MessageClass_anyOf::LPP: {
        // N1 LPP Container Present

        std::string n1_content_id =
            n1N2MessageTransferReqData.getN1MessageContainer()
                .getN1MessageContent()
                .getContentId();
        Logger::amf_server().debug("N1 Content Id: %s", n1_content_id.c_str());
        if (parts.count(n1_content_id) == 0 ||
            parts[n1_content_id].body.size() == 0) {
          code = oai::common::sbi::http_status_code::BAD_REQUEST;
          response_json["cause"] =
              n1_n2_message_transfer_cause_e2str[N1_MSG_NOT_TRANSFERRED];

          res.write_head(code);
          res.end(response_json.dump().c_str());
          return;
        }
        bstring n1lpp = nullptr;

        amf_conv::msg_str_2_msg_hex(
            parts[n1_content_id].body.substr(
                0, parts[n1_content_id].body.length()),
            n1lpp);
        oai::utils::output_wrapper::print_buffer(
            "amf_server", "Received N1 LPP", (uint8_t*) bdata(n1lpp),
            blength(n1lpp));

        itti_msg->n1lpp        = bstrcpy(n1lpp);
        itti_msg->is_n1lpp_set = true;

        if (n1N2MessageTransferReqData.lcsCorrelationIdIsSet()) {
          itti_msg->lcs_correlation_id = std::make_optional<std::string>(
              n1N2MessageTransferReqData.getLcsCorrelationId());
          Logger::amf_server().debug(
              "LCS Correlation ID: %s",
              n1N2MessageTransferReqData.getLcsCorrelationId().c_str());
        }

      } break;

      default: {
        // TODO:
        res.write_head(oai::common::sbi::http_status_code::BAD_REQUEST);
        res.end(
            "N1N2MessageCollectionDocumentApiImpl::n1_n2_message_transfer API "
            "(Unsupported N1 Message Class)");
        return;
      }
    }
  }

  if (!request_valid) {
    response_json["cause"] =
        n1_n2_message_transfer_cause_e2str[N1_MSG_NOT_TRANSFERRED];
    // Send response to the NF Service Consumer (e.g., SMF)
    res.write_head(oai::common::sbi::http_status_code::BAD_REQUEST);
    res.end(response_json.dump().c_str());
    return;
  }

  response_json["cause"] =
      n1_n2_message_transfer_cause_e2str[N1_N2_TRANSFER_INITIATED];
  code = oai::common::sbi::http_status_code::OK;

  // Stored with the buffered payload and logged when it is dropped. The
  // N1N2TransferFailureNotification itself is not sent yet.
  if (n1N2MessageTransferReqData.n1n2FailureTxfNotifURIIsSet()) {
    itti_msg->n1n2_failure_txf_notif_uri =
        n1N2MessageTransferReqData.getN1n2FailureTxfNotifURI();
  }

  // PPI is only carried along to fill the PAGING's optional Paging Priority
  // IE; its presence does not mean that the UE must be paged. TS 29.571
  // defines it as 0..7, so anything else is ignored.
  itti_msg->is_ppi_set = false;
  if (n1N2MessageTransferReqData.ppiIsSet()) {
    const int32_t ppi = n1N2MessageTransferReqData.getPpi();
    if ((ppi >= 0) && (ppi <= 7)) {
      itti_msg->is_ppi_set = true;
      itti_msg->ppi        = static_cast<uint8_t>(ppi);
    } else {
      Logger::amf_server().warn("Ignoring out-of-range PPI %d", ppi);
    }
  }

  // The UE's CM state decides between paging and direct delivery, and so the
  // response code (TS 29.518 §5.2.2.3.1): a CM-IDLE UE has its N1/N2 SM
  // payload buffered and is paged (202 ATTEMPTING_TO_REACH_UE); a
  // CM-CONNECTED UE gets it now (200 N1_N2_TRANSFER_INITIATED). The AMF APP
  // task takes the same decision through the same helper.
  if ((itti_msg->is_n1sm_set || itti_msg->is_n2sm_set) &&
      amf_app_inst->is_ue_cm_idle(supi)) {
    response_json["cause"] =
        n1_n2_message_transfer_cause_e2str[ATTEMPTING_TO_REACH_UE];
    code = oai::common::sbi::http_status_code::ACCEPTED;
  }

  // Send response to the NF Service Consumer (e.g., SMF)
  res.write_head(code);
  res.end(response_json.dump().c_str());

  // Process N1N2 Message Transfer Request in AMF APP
  int ret = itti_inst->send_msg(itti_msg);
  if (0 != ret) {
    Logger::amf_server().error(
        "Could not send ITTI message %s to task TASK_AMF_N2",
        itti_msg->get_msg_name());
  }

  oai::utils::utils::bdestroy_wrapper(&n1sm);
  oai::utils::utils::bdestroy_wrapper(&n2sm);
  oai::utils::utils::bdestroy_wrapper(&nrppa_pdu);
  oai::utils::utils::bdestroy_wrapper(&routing_id);
}

//------------------------------------------------------------------------------
void amf_http2_server::n1_message_notify_handler(
    const std::string& ueContextId,
    std::unordered_map<std::string, oai::utils::mime_part>& parts,
    const response& res) {
  Logger::amf_server().debug("Receive N1MessageNotify, handling...");

  nlohmann::json response_json = {};
  response_json["cause"] =
      n1_n2_message_transfer_cause_e2str[N1_N2_TRANSFER_INITIATED];
  uint32_t code = oai::common::sbi::http_status_code::NO_CONTENT;

  std::string supi                            = ueContextId;
  N1MessageNotification n1MessageNotification = {};
  if (parts.count(oai::utils::JSON_CONTENT_ID_MIME) == 0 ||
      !oai::amf::sbi::parse_json_body(
          parts[oai::utils::JSON_CONTENT_ID_MIME].body,
          n1MessageNotification)) {
    return send_response(res, oai::common::sbi::http_status_code::BAD_REQUEST);
  }

  Logger::amf_server().debug("N1MessageContainer is present, handling...");

  std::shared_ptr<itti_sbi_n1_message_notification> itti_msg =
      std::make_shared<itti_sbi_n1_message_notification>(
          TASK_AMF_SBI, TASK_AMF_APP);

  switch (n1MessageNotification.getN1MessageContainer()
              .getN1MessageClass()
              .getEnumValue()) {
    case N1MessageClass_anyOf::eN1MessageClass_anyOf::SM: {
      // N1 SM Container Present
      std::string n1_content_id = n1MessageNotification.getN1MessageContainer()
                                      .getN1MessageContent()
                                      .getContentId();
      Logger::amf_server().debug("N1 Content Id: %s", n1_content_id.c_str());

      if (parts.count(n1_content_id) == 0 ||
          parts[n1_content_id].body.size() == 0) {
        code = oai::common::sbi::http_status_code::BAD_REQUEST;
        response_json["cause"] =
            n1_n2_message_transfer_cause_e2str[N1_MSG_NOT_TRANSFERRED];
      } else {
        itti_msg->notification_msg = n1MessageNotification;
        itti_msg->ue_id            = supi;
        itti_msg->n1sm             = parts[n1_content_id].body;
      }
    } break;

    case N1MessageClass_anyOf::eN1MessageClass_anyOf::LPP: {  // UPLINK

      std::string n1_content_id = n1MessageNotification.getN1MessageContainer()
                                      .getN1MessageContent()
                                      .getContentId();
      Logger::amf_server().debug("N1 Content Id: %s", n1_content_id.c_str());
      if (parts.count(n1_content_id) == 0 ||
          parts[n1_content_id].body.size() == 0) {
        code = oai::common::sbi::http_status_code::BAD_REQUEST;
        response_json["cause"] =
            n1_n2_message_transfer_cause_e2str[N1_MSG_NOT_TRANSFERRED];
      } else {
        itti_msg->notification_msg = n1MessageNotification;
        itti_msg->ue_id            = supi;
        itti_msg->n1sm             = parts[n1_content_id].body;
      }

      // TODO:
    } break;

    default: {
      code = oai::common::sbi::http_status_code::BAD_REQUEST;
      response_json["cause"] =
          n1_n2_message_transfer_cause_e2str[N1_MSG_NOT_TRANSFERRED];
    }
  }

  // Send response to the NF Service Consumer (e.g., SMF)
  res.write_head(code);
  if (code == oai::common::sbi::http_status_code::NO_CONTENT) {
    res.end();
    // Process N1N2 Message Transfer Request in AMF APP
    int ret = itti_inst->send_msg(itti_msg);
    if (0 != ret) {
      Logger::amf_server().error(
          "Could not send ITTI message %s to task TASK_AMF_N2",
          itti_msg->get_msg_name());
    }
  } else {
    res.end(response_json.dump().c_str());
  }
}

//------------------------------------------------------------------------------
void amf_http2_server::n1_n2_message_subscribe_handler(
    const std::string& ueContextId,
    const UeN1N2InfoSubscriptionCreateData& ueN1N2InfoSubscriptionCreateData,
    const response& res) {
  Logger::amf_server().debug("Receive N1N2MessageSubscriber, handling...");
  Logger::amf_server().debug("UE Context ID (%s)", ueContextId.c_str());

  header_map h;

  // Generate a promise and associate this promise to the ITTI message
  uint32_t promise_id = {};
  boost::shared_ptr<boost::promise<nlohmann::json>> p =
      boost::make_shared<boost::promise<nlohmann::json>>();
  boost::shared_future<nlohmann::json> f = p->get_future();
  m_amf_app->store_promise(promise_id, p);
  Logger::amf_n1().debug("Promise ID generated %d", promise_id);

  // Handle the N1N2SubscribeMessage in amf_app
  std::shared_ptr<itti_sbi_n1n2_message_subscribe> itti_msg =
      std::make_shared<itti_sbi_n1n2_message_subscribe>(
          TASK_AMF_SBI, TASK_AMF_APP, promise_id);

  itti_msg->ue_cxt_id         = ueContextId;
  itti_msg->subscription_data = ueN1N2InfoSubscriptionCreateData;
  itti_msg->promise_id        = promise_id;

  int ret = itti_inst->send_msg(itti_msg);
  if (0 != ret) {
    Logger::amf_server().error(
        "Could not send ITTI message %s to task TASK_AMF_APP",
        itti_msg->get_msg_name());
  }

  // Wait for the result available and process accordingly
  std::optional<nlohmann::json> result_opt = std::nullopt;
  oai::utils::utils::wait_for_result(f, result_opt);

  if (result_opt.has_value()) {
    Logger::amf_server().debug("Got result for promise ID %d", promise_id);
    nlohmann::json result = result_opt.value();
    // process data
    std::string location        = {};
    uint32_t http_response_code = 0;
    if (result.find(kSbiResponseHeaderLocation) != result.end()) {
      location = result[kSbiResponseHeaderLocation].get<std::string>();
    }

    if (result.find(kSbiResponseHttpResponseCode) != result.end()) {
      http_response_code = result[kSbiResponseHttpResponseCode].get<int>();
    }

    // UeN1N2InfoSubscriptionCreatedData
    nlohmann::json json_data = {};
    if (result.find(kSbiResponseJsonData) != result.end()) {
      json_data = result[kSbiResponseJsonData];
    }

    if (http_response_code == oai::common::sbi::http_status_code::CREATED) {
      h.insert(std::make_pair<std::string, header_value>(
          "Location", {location, false}));
      h.insert(std::make_pair<std::string, header_value>(
          "Content-Type", {"application/json", false}));

      res.write_head(oai::common::sbi::http_status_code::CREATED, h);
      res.end(json_data.dump().c_str());

    } else {
      send_response(res, http_response_code);
    }
  } else {
    send_response(res, oai::common::sbi::http_status_code::GATEWAY_TIMEOUT);
  }

  // Remove the promise from the list since the result is processed or not
  // available
  amf_app_inst->remove_promise(promise_id);
}

//------------------------------------------------------------------------------
void amf_http2_server::n1_n2_message_unsubscribe_handler(
    const std::string& ueContextId, const std::string& subscriptionId,
    const response& res) {
  Logger::amf_server().debug("Receive N1N2MessageUnsubscriber, handling...");
  Logger::amf_server().debug(
      "UE Context ID %s, Subscription ID %s", ueContextId.c_str(),
      subscriptionId.c_str());

  header_map h;

  // Generate a promise and associate this promise to the ITTI message
  uint32_t promise_id = {};
  boost::shared_ptr<boost::promise<nlohmann::json>> p =
      boost::make_shared<boost::promise<nlohmann::json>>();
  boost::shared_future<nlohmann::json> f = p->get_future();
  m_amf_app->store_promise(promise_id, p);
  Logger::amf_server().debug("Promise ID generated %d", promise_id);

  // Handle the N1N2UnsubscribeMessage in amf_app
  std::shared_ptr<itti_sbi_n1n2_message_unsubscribe> itti_msg =
      std::make_shared<itti_sbi_n1n2_message_unsubscribe>(
          TASK_AMF_SBI, TASK_AMF_APP, promise_id);

  itti_msg->ue_cxt_id       = ueContextId;
  itti_msg->subscription_id = subscriptionId;
  itti_msg->promise_id      = promise_id;

  int ret = itti_inst->send_msg(itti_msg);
  if (0 != ret) {
    Logger::amf_server().error(
        "Could not send ITTI message %s to task TASK_AMF_APP",
        itti_msg->get_msg_name());
  }

  // Wait for the result available and process accordingly
  std::optional<nlohmann::json> result_opt = std::nullopt;
  oai::utils::utils::wait_for_result(f, result_opt);

  if (result_opt.has_value()) {
    Logger::amf_server().debug("Got result for promise ID %d", promise_id);
    nlohmann::json result = result_opt.value();
    // process data
    uint32_t http_response_code = 0;
    nlohmann::json json_data    = {};

    if (result.find(kSbiResponseHttpResponseCode) != result.end()) {
      http_response_code = result[kSbiResponseHttpResponseCode].get<int>();
    }

    if (http_response_code == oai::common::sbi::http_status_code::NO_CONTENT) {
      send_response(res, http_response_code);
    } else {
      // Problem details
      if (result.find("ProblemDetails") != result.end()) {
        json_data = result["ProblemDetails"];
      }

      h.emplace("content-type", header_value{"application/problem+json"});
      res.write_head(http_response_code);
      res.end(json_data.dump().c_str());
    }
  } else {
    res.write_head(oai::common::sbi::http_status_code::GATEWAY_TIMEOUT, h);
    res.end();
  }
  // Remove the promise from the list since the result is processed or not
  // available
  amf_app_inst->remove_promise(promise_id);
}

//------------------------------------------------------------------------------
void amf_http2_server::non_ue_n2_info_subscribe_handler(
    const NonUeN2InfoSubscriptionCreateData& subscriptionCreateData,
    const response& res) {
  Logger::amf_server().debug("Receive NonUeN2InfoSubscribe, handling...");

  header_map h;

  // Generate a promise and associate this promise to the ITTI message
  uint32_t promise_id = {};

  boost::shared_ptr<boost::promise<nlohmann::json>> p =
      boost::make_shared<boost::promise<nlohmann::json>>();
  boost::shared_future<nlohmann::json> f = p->get_future();
  m_amf_app->store_promise(promise_id, p);
  Logger::amf_server().debug("Promise ID generated %d", promise_id);

  // Handle the NonUeN2InfoSubscribe in amf_app
  std::shared_ptr<itti_sbi_non_ue_n2_info_subscribe> itti_msg =
      std::make_shared<itti_sbi_non_ue_n2_info_subscribe>(
          TASK_AMF_SBI, TASK_AMF_APP, promise_id);

  itti_msg->subscription_data = subscriptionCreateData;
  itti_msg->promise_id        = promise_id;

  int ret = itti_inst->send_msg(itti_msg);
  if (0 != ret) {
    Logger::amf_server().error(
        "Could not send ITTI message %s to task TASK_AMF_APP",
        itti_msg->get_msg_name());
  }

  // Wait for the result available and process accordingly
  std::optional<nlohmann::json> result_opt = std::nullopt;
  oai::utils::utils::wait_for_result(f, result_opt);

  if (result_opt.has_value()) {
    Logger::amf_server().debug("Got result for promise ID %d", promise_id);
    nlohmann::json result = result_opt.value();
    // process data
    std::string location        = {};
    uint32_t http_response_code = 0;
    if (result.find(kSbiResponseHeaderLocation) != result.end()) {
      location = result[kSbiResponseHeaderLocation].get<std::string>();
    }

    if (result.find(kSbiResponseHttpResponseCode) != result.end()) {
      http_response_code = result[kSbiResponseHttpResponseCode].get<int>();
    }

    // NonUeN2InfoSubscriptionCreatedData
    nlohmann::json json_data = {};
    if (result.find(kSbiResponseJsonData) != result.end()) {
      json_data = result[kSbiResponseJsonData];
    }

    if (http_response_code == oai::common::sbi::http_status_code::CREATED) {
      h.insert(std::make_pair<std::string, header_value>(
          "Location", {location, false}));
      h.insert(std::make_pair<std::string, header_value>(
          "Content-Type", {"application/json", false}));

      res.write_head(oai::common::sbi::http_status_code::CREATED, h);
      res.end(json_data.dump().c_str());

    } else {
      send_response(res, http_response_code);
    }
  } else {
    send_response(res, oai::common::sbi::http_status_code::GATEWAY_TIMEOUT);
  }
  // Remove the promise from the list since the result is processed or not
  // available
  amf_app_inst->remove_promise(promise_id);
}

//------------------------------------------------------------------------------
void amf_http2_server::non_ue_n2_info_unsubscribe_handler(
    const std::string& subscriptionId, const response& res) {
  Logger::amf_server().debug("Receive NonUeN2InfoUnSubscribe, handling...");
  Logger::amf_server().debug("Subscription ID %s", subscriptionId.c_str());

  header_map h;

  // Generate a promise and associate this promise to the ITTI message
  uint32_t promise_id = {};
  boost::shared_ptr<boost::promise<nlohmann::json>> p =
      boost::make_shared<boost::promise<nlohmann::json>>();
  boost::shared_future<nlohmann::json> f = p->get_future();
  m_amf_app->store_promise(promise_id, p);
  Logger::amf_server().debug("Promise ID generated %d", promise_id);

  // Handle the NonUEN2InfoUnsubscribe in amf_app
  std::shared_ptr<itti_sbi_non_ue_n2_info_unsubscribe> itti_msg =
      std::make_shared<itti_sbi_non_ue_n2_info_unsubscribe>(
          TASK_AMF_SBI, TASK_AMF_APP, promise_id);

  itti_msg->subscription_id = subscriptionId;
  itti_msg->promise_id      = promise_id;

  int ret = itti_inst->send_msg(itti_msg);
  if (0 != ret) {
    Logger::amf_server().error(
        "Could not send ITTI message %s to task TASK_AMF_APP",
        itti_msg->get_msg_name());
  }

  // Wait for the result available and process accordingly
  std::optional<nlohmann::json> result_opt = std::nullopt;
  oai::utils::utils::wait_for_result(f, result_opt);

  if (result_opt.has_value()) {
    Logger::amf_server().debug("Got result for promise ID %d", promise_id);
    nlohmann::json result = result_opt.value();
    // process data
    uint32_t http_response_code = 0;
    nlohmann::json json_data    = {};

    if (result.find(kSbiResponseHttpResponseCode) != result.end()) {
      http_response_code = result[kSbiResponseHttpResponseCode].get<int>();
    }

    if (http_response_code == oai::common::sbi::http_status_code::NO_CONTENT) {
      send_response(res, http_response_code);
    } else {
      // Problem details
      if (result.find("ProblemDetails") != result.end()) {
        json_data = result["ProblemDetails"];
      }

      h.emplace("content-type", header_value{"application/problem+json"});
      res.write_head(http_response_code);
      res.end(json_data.dump().c_str());
    }
  } else {
    res.write_head(oai::common::sbi::http_status_code::GATEWAY_TIMEOUT, h);
    res.end();
  }
  // Remove the promise from the list since the result is processed or not
  // available
  amf_app_inst->remove_promise(promise_id);
}

//------------------------------------------------------------------------------
void amf_http2_server::amf_status_change_subscribe_handler(
    const SubscriptionData& subscription_data, const response& res) {
  Logger::amf_server().info("Received AMFStatusChangeSubscribe Request");

  header_map h;

  // Generate a promise and associate this promise to the ITTI message
  uint32_t promise_id = {};
  boost::shared_ptr<boost::promise<nlohmann::json>> p =
      boost::make_shared<boost::promise<nlohmann::json>>();
  m_amf_app->store_promise(promise_id, p);
  boost::shared_future<nlohmann::json> f = p->get_future();
  Logger::amf_app().debug("Promise ID generated %ld", promise_id);

  // Handle the AMFStatusChangeSubscription in amf_app
  std::shared_ptr<itti_sbi_amf_status_change_subscribe_request> itti_msg =
      std::make_shared<itti_sbi_amf_status_change_subscribe_request>(
          AMF_SERVER, TASK_AMF_APP, promise_id);
  itti_msg->subscription_data = subscription_data;
  itti_msg->promise_id        = promise_id;

  int ret = itti_inst->send_msg(itti_msg);
  if (0 != ret) {
    Logger::amf_server().error(
        "Could not send ITTI message %s to task TASK_AMF_APP",
        itti_msg->get_msg_name());
  }

  // Wait for the response available and process accordingly
  std::optional<nlohmann::json> result_opt = std::nullopt;
  oai::utils::utils::wait_for_result(f, result_opt);

  if (result_opt.has_value()) {
    Logger::amf_server().debug("Got result for promise ID %d", promise_id);
    nlohmann::json result = result_opt.value();
    // process data
    uint32_t http_response_code = 0;
    nlohmann::json json_data    = {};

    if (result.find(kSbiResponseHttpResponseCode) != result.end()) {
      http_response_code = result[kSbiResponseHttpResponseCode].get<int>();
    }

    if (http_response_code == oai::common::sbi::http_status_code::CREATED) {
      if (result.find(kSbiResponseJsonData) != result.end()) {
        json_data = result[kSbiResponseJsonData];
      }

      if (result.find(kSbiResponseHeaderLocation) != result.end()) {
        std::string location =
            result[kSbiResponseHeaderLocation].get<std::string>();
        h.insert(std::make_pair<std::string, header_value>(
            "Location", {location, false}));
      }

      h.insert(std::make_pair<std::string, header_value>(
          "Content-Type", {"application/json", false}));
      res.write_head(oai::common::sbi::http_status_code::CREATED, h);
      res.end(json_data.dump().c_str());

    } else {
      // Problem details
      if (result.find("ProblemDetails") != result.end()) {
        json_data = result["ProblemDetails"];
      }

      h.emplace("content-type", header_value{"application/problem+json"});
      res.write_head(http_response_code);
      res.end(json_data.dump().c_str());
    }
  } else {
    send_response(res, oai::common::sbi::http_status_code::GATEWAY_TIMEOUT);
  }
  // Remove the promise from the list since the result is processed or not
  // available
  amf_app_inst->remove_promise(promise_id);
}

//------------------------------------------------------------------------------
void amf_http2_server::amf_status_change_unsubscribe_handler(
    const std::string& subscription_id, const response& res) {
  Logger::amf_server().info("Received AMFStatusChangeUnsubscribe Request");
  header_map h;

  // Generate a promise and associate this promise to the ITTI message
  uint32_t promise_id = {};
  boost::shared_ptr<boost::promise<nlohmann::json>> p =
      boost::make_shared<boost::promise<nlohmann::json>>();
  m_amf_app->store_promise(promise_id, p);
  boost::shared_future<nlohmann::json> f = p->get_future();
  Logger::amf_app().debug("Promise ID generated %ld", promise_id);

  // Handle the AMFStatusChangeUnsubscribe in amf_app
  std::shared_ptr<itti_sbi_amf_status_change_unsubscribe_request> itti_msg =
      std::make_shared<itti_sbi_amf_status_change_unsubscribe_request>(
          AMF_SERVER, TASK_AMF_APP, promise_id);
  itti_msg->subscription_id = subscription_id;
  itti_msg->promise_id      = promise_id;

  int ret = itti_inst->send_msg(itti_msg);
  if (0 != ret) {
    Logger::amf_server().error(
        "Could not send ITTI message %s to task TASK_AMF_APP",
        itti_msg->get_msg_name());
  }

  // Wait for the response available and process accordingly
  std::optional<nlohmann::json> result_opt = std::nullopt;
  oai::utils::utils::wait_for_result(f, result_opt);

  if (result_opt.has_value()) {
    Logger::amf_server().debug("Got result for promise ID %d", promise_id);
    nlohmann::json result = result_opt.value();
    // process data
    uint32_t http_response_code = 0;
    nlohmann::json json_data    = {};

    if (result.find(kSbiResponseHttpResponseCode) != result.end()) {
      http_response_code = result[kSbiResponseHttpResponseCode].get<int>();
    }

    if (http_response_code == oai::common::sbi::http_status_code::NO_CONTENT) {
      h.insert(std::make_pair<std::string, header_value>(
          "Content-Type", {"application/json", false}));
      res.write_head(oai::common::sbi::http_status_code::NO_CONTENT);
      res.end();

    } else {
      // Problem details
      if (result.find("ProblemDetails") != result.end()) {
        json_data = result["ProblemDetails"];
      }

      h.emplace("content-type", header_value{"application/problem+json"});
      res.write_head(http_response_code);
      res.end(json_data.dump().c_str());
    }
  } else {
    send_response(res, oai::common::sbi::http_status_code::GATEWAY_TIMEOUT);
  }
  // Remove the promise from the list since the result is processed or not
  // available
  amf_app_inst->remove_promise(promise_id);
}

//------------------------------------------------------------------------------
void amf_http2_server::amf_status_change_subscribe_modify_handler(
    const std::string& subscription_id,
    const SubscriptionData& subscription_data, const response& res) {
  Logger::amf_server().info("Received AMFStatusChangeSubscribeModify");

  header_map h;

  // Generate a promise and associate this promise to the ITTI message
  uint32_t promise_id = {};
  boost::shared_ptr<boost::promise<nlohmann::json>> p =
      boost::make_shared<boost::promise<nlohmann::json>>();
  m_amf_app->store_promise(promise_id, p);
  boost::shared_future<nlohmann::json> f = p->get_future();
  Logger::amf_app().debug("Promise ID generated %ld", promise_id);

  // Handle the AMFStatusChangeSubscription in amf_app
  std::shared_ptr<itti_sbi_amf_status_change_subscribe_modify> itti_msg =
      std::make_shared<itti_sbi_amf_status_change_subscribe_modify>(
          AMF_SERVER, TASK_AMF_APP, promise_id);
  itti_msg->subscription_id   = subscription_id;
  itti_msg->subscription_data = subscription_data;
  itti_msg->promise_id        = promise_id;

  int ret = itti_inst->send_msg(itti_msg);
  if (0 != ret) {
    Logger::amf_server().error(
        "Could not send ITTI message %s to task TASK_AMF_APP",
        itti_msg->get_msg_name());
  }

  // Wait for the response available and process accordingly
  std::optional<nlohmann::json> result_opt = std::nullopt;
  oai::utils::utils::wait_for_result(f, result_opt);

  if (result_opt.has_value()) {
    Logger::amf_server().debug("Got result for promise ID %d", promise_id);
    nlohmann::json result = result_opt.value();
    // process data
    uint32_t http_response_code = 0;
    nlohmann::json json_data    = {};

    if (result.find(kSbiResponseHttpResponseCode) != result.end()) {
      http_response_code = result[kSbiResponseHttpResponseCode].get<int>();
    }

    if (http_response_code == oai::common::sbi::http_status_code::OK) {
      if (result.find(kSbiResponseJsonData) != result.end()) {
        json_data = result[kSbiResponseJsonData];
      }

      h.insert(std::make_pair<std::string, header_value>(
          "Content-Type", {"application/json", false}));
      res.write_head(oai::common::sbi::http_status_code::OK, h);
      res.end(json_data.dump().c_str());

    } else if (
        http_response_code == oai::common::sbi::http_status_code::NO_CONTENT) {
      h.insert(std::make_pair<std::string, header_value>(
          "Content-Type", {"application/json", false}));
      res.write_head(oai::common::sbi::http_status_code::NO_CONTENT, h);
      res.end();
    } else {
      // Problem details
      if (result.find("ProblemDetails") != result.end()) {
        json_data = result["ProblemDetails"];
      }

      h.emplace("content-type", header_value{"application/problem+json"});
      res.write_head(http_response_code);
      res.end(json_data.dump().c_str());
    }
  } else {
    send_response(res, oai::common::sbi::http_status_code::GATEWAY_TIMEOUT);
  }
  // Remove the promise from the list since the result is processed or not
  // available
  amf_app_inst->remove_promise(promise_id);
}

//------------------------------------------------------------------------------
void amf_http2_server::status_notify_handler(
    const std::string& ueContextId, uint8_t pduSessionId,
    const SmContextStatusNotification& statusNotification,
    const response& res) {
  Logger::amf_server().debug("Receive an NF Status Notify, handling...");
  header_map h;

  // Generate a promise and associate this promise to the ITTI message
  uint32_t promise_id = {};
  boost::shared_ptr<boost::promise<nlohmann::json>> p =
      boost::make_shared<boost::promise<nlohmann::json>>();
  boost::shared_future<nlohmann::json> f = p->get_future();
  m_amf_app->store_promise(promise_id, p);
  Logger::amf_server().debug("Promise ID generated %d", promise_id);

  // Handle the PDU Session Release in amf_app
  std::shared_ptr<itti_sbi_pdu_session_release_notif> itti_msg =
      std::make_shared<itti_sbi_pdu_session_release_notif>(
          TASK_AMF_SBI, TASK_AMF_APP, promise_id);

  itti_msg->promise_id                  = promise_id;
  itti_msg->ue_id                       = ueContextId;
  itti_msg->pdu_session_id              = pduSessionId;
  itti_msg->smContextStatusNotification = statusNotification;

  int ret = itti_inst->send_msg(itti_msg);
  if (0 != ret) {
    Logger::amf_server().error(
        "Could not send ITTI message %s to task TASK_AMF_APP",
        itti_msg->get_msg_name());
  }

  // Wait for the response available and process accordingly
  std::optional<nlohmann::json> result_opt = std::nullopt;
  oai::utils::utils::wait_for_result(f, result_opt);

  if (result_opt.has_value()) {
    Logger::amf_server().debug("Got result for promise ID %d", promise_id);
    nlohmann::json result = result_opt.value();
    // process data
    uint32_t http_response_code = 0;
    nlohmann::json json_data    = {};

    if (result.find(kSbiResponseHttpResponseCode) != result.end()) {
      http_response_code = result[kSbiResponseHttpResponseCode].get<int>();
    }

    if (http_response_code == oai::common::sbi::http_status_code::OK) {
      if (result.find(kSbiResponseJsonData) != result.end()) {
        json_data = result[kSbiResponseJsonData];
      }

      h.emplace("content-type", header_value{"application/json"});
      res.write_head(http_response_code);
      res.end(json_data.dump().c_str());

    } else {
      // Problem details
      if (result.find("ProblemDetails") != result.end()) {
        json_data = result["ProblemDetails"];
      }

      h.emplace("content-type", header_value{"application/problem+json"});
      res.write_head(http_response_code);
      res.end(json_data.dump().c_str());
    }

  } else {
    send_response(res, oai::common::sbi::http_status_code::GATEWAY_TIMEOUT);
  }
  // Remove the promise from the list since the result is processed or not
  // available
  amf_app_inst->remove_promise(promise_id);
}
//------------------------------------------------------------------------------
void amf_http2_server::get_configuration_handler(const response& res) {
  Logger::amf_server().debug("Get AMFConfiguration, handling...");
  header_map h;

  // Generate a promise and associate this promise to the ITTI message
  uint32_t promise_id = {};

  boost::shared_ptr<boost::promise<nlohmann::json>> p =
      boost::make_shared<boost::promise<nlohmann::json>>();
  boost::shared_future<nlohmann::json> f = p->get_future();
  m_amf_app->store_promise(promise_id, p);
  Logger::amf_server().debug("Promise ID generated %d", promise_id);

  // Handle the AMFConfiguration in amf_app
  std::shared_ptr<itti_sbi_amf_configuration> itti_msg =
      std::make_shared<itti_sbi_amf_configuration>(
          TASK_AMF_SBI, TASK_AMF_APP, promise_id);

  itti_msg->promise_id = promise_id;

  int ret = itti_inst->send_msg(itti_msg);
  if (0 != ret) {
    Logger::amf_server().error(
        "Could not send ITTI message %s to task TASK_AMF_APP",
        itti_msg->get_msg_name());
  }

  // Wait for the response available and process accordingly
  std::optional<nlohmann::json> result_opt = std::nullopt;
  oai::utils::utils::wait_for_result(f, result_opt);

  if (result_opt.has_value()) {
    Logger::amf_server().debug("Got result for promise ID %d", promise_id);
    nlohmann::json result = result_opt.value();
    // process data
    uint32_t http_response_code = 0;
    nlohmann::json json_data    = {};

    if (result.find(kSbiResponseHttpResponseCode) != result.end()) {
      http_response_code = result[kSbiResponseHttpResponseCode].get<int>();
    }

    if (http_response_code == oai::common::sbi::http_status_code::OK) {
      if (result.find(kSbiResponseJsonData) != result.end()) {
        json_data = result[kSbiResponseJsonData];
      }

      h.emplace("content-type", header_value{"application/json"});
      res.write_head(http_response_code);
      res.end(json_data.dump().c_str());

    } else {
      // Problem details
      if (result.find("ProblemDetails") != result.end()) {
        json_data = result["ProblemDetails"];
      }

      h.emplace("content-type", header_value{"application/problem+json"});
      res.write_head(http_response_code);
      res.end(json_data.dump().c_str());
    }
  } else {
    send_response(res, oai::common::sbi::http_status_code::GATEWAY_TIMEOUT);
  }
  // Remove the promise from the list since the result is processed or not
  // available
  amf_app_inst->remove_promise(promise_id);
}

//------------------------------------------------------------------------------
void amf_http2_server::update_configuration_handler(
    nlohmann::json& configuration_info, const response& res) {
  header_map h;

  Logger::amf_server().debug("Update AMFConfiguration, handling...");

  // Generate a promise and associate this promise to the ITTI message
  uint32_t promise_id = {};

  boost::shared_ptr<boost::promise<nlohmann::json>> p =
      boost::make_shared<boost::promise<nlohmann::json>>();
  boost::shared_future<nlohmann::json> f = p->get_future();
  m_amf_app->store_promise(promise_id, p);
  Logger::amf_server().debug("Promise ID generated %d", promise_id);

  // Handle the AMFConfiguration in amf_app
  std::shared_ptr<itti_sbi_update_amf_configuration> itti_msg =
      std::make_shared<itti_sbi_update_amf_configuration>(
          TASK_AMF_SBI, TASK_AMF_APP, promise_id);

  itti_msg->promise_id    = promise_id;
  itti_msg->configuration = configuration_info;

  int ret = itti_inst->send_msg(itti_msg);
  if (0 != ret) {
    Logger::amf_server().error(
        "Could not send ITTI message %s to task TASK_AMF_APP",
        itti_msg->get_msg_name());
  }

  // Wait for the response available and process accordingly
  std::optional<nlohmann::json> result_opt = std::nullopt;
  oai::utils::utils::wait_for_result(f, result_opt);

  if (result_opt.has_value()) {
    Logger::amf_server().debug("Got result for promise ID %d", promise_id);
    nlohmann::json result = result_opt.value();

    // process data
    uint32_t http_response_code = {0};
    nlohmann::json json_data    = {};

    if (result.find(kSbiResponseHttpResponseCode) != result.end()) {
      http_response_code = result[kSbiResponseHttpResponseCode].get<int>();
    }

    if (http_response_code == oai::common::sbi::http_status_code::OK) {
      if (result.find(kSbiResponseJsonData) != result.end()) {
        json_data = result[kSbiResponseJsonData];
      }
      h.emplace("content-type", header_value{"application/json"});
      res.write_head(http_response_code);
      res.end(json_data.dump().c_str());
    } else {
      // Problem details
      if (result.find("ProblemDetails") != result.end()) {
        json_data = result["ProblemDetails"];
      }

      h.emplace("content-type", header_value{"application/problem+json"});
      res.write_head(http_response_code);
      res.end(json_data.dump().c_str());
    }

  } else {
    send_response(res, oai::common::sbi::http_status_code::GATEWAY_TIMEOUT);
  }
  // Remove the promise from the list since the result is processed or not
  // available
  amf_app_inst->remove_promise(promise_id);
}

//------------------------------------------------------------------------------
void amf_http2_server::update_policy_notification_handler(
    const std::string& ue_context_id, const PolicyUpdate& policy_update,
    const response& res) {
  Logger::amf_server().debug(
      "Receive an PolicyUpdateNotification, handling...");
  header_map h;

  // Generate a promise and associate this promise to the ITTI message
  uint32_t promise_id = {};

  boost::shared_ptr<boost::promise<nlohmann::json>> p =
      boost::make_shared<boost::promise<nlohmann::json>>();
  boost::shared_future<nlohmann::json> f = p->get_future();
  m_amf_app->store_promise(promise_id, p);
  Logger::amf_server().debug("Promise ID generated %d", promise_id);

  // Handle the PolicyUpdateNotification in amf_app
  std::shared_ptr<itti_sbi_am_policy_update_notification> itti_msg =
      std::make_shared<itti_sbi_am_policy_update_notification>(
          TASK_AMF_SBI, TASK_AMF_APP, promise_id);

  itti_msg->promise_id    = promise_id;
  itti_msg->supi          = ue_context_id;
  itti_msg->policy_update = policy_update;

  int ret = itti_inst->send_msg(itti_msg);
  if (0 != ret) {
    Logger::amf_server().error(
        "Could not send ITTI message %s to task TASK_AMF_APP",
        itti_msg->get_msg_name());
  }

  // Wait for the response available and process accordingly
  std::optional<nlohmann::json> result_opt = std::nullopt;
  oai::utils::utils::wait_for_result(f, result_opt);

  if (result_opt.has_value()) {
    Logger::amf_server().debug("Got result for promise ID %d", promise_id);
    nlohmann::json result = result_opt.value();
    // process data
    uint32_t http_response_code = 0;
    nlohmann::json json_data    = {};

    if (result.find(kSbiResponseHttpResponseCode) != result.end()) {
      http_response_code = result[kSbiResponseHttpResponseCode].get<int>();
    }

    if (http_response_code == oai::common::sbi::http_status_code::OK) {
      if (result.find(kSbiResponseJsonData) != result.end()) {
        json_data = result[kSbiResponseJsonData];
      }

      h.emplace("content-type", header_value{"application/json"});
      res.write_head(http_response_code);
      res.end(json_data.dump().c_str());

    } else {
      // Problem details
      if (result.find(kSbiResponseJsonData) != result.end()) {
        json_data = result[kSbiResponseJsonData];
      }

      h.emplace("content-type", header_value{"application/problem+json"});
      res.write_head(http_response_code);
      res.end(json_data.dump().c_str());
    }

  } else {
    send_response(res, oai::common::sbi::http_status_code::GATEWAY_TIMEOUT);
  }
  // Remove the promise from the list since the result is processed or not
  // available
  amf_app_inst->remove_promise(promise_id);
}

//------------------------------------------------------------------------------
void amf_http2_server::terminate_policy_notification_handler(
    const std::string& ue_context_id,
    const TerminationNotification& termination_notification,
    const response& res) {
  Logger::amf_server().debug(
      "Receive an policyAssocitionTerminationRequestNotification, handling...");
  header_map h;

  // Generate a promise and associate this promise to the ITTI message
  uint32_t promise_id = {};
  boost::shared_ptr<boost::promise<nlohmann::json>> p =
      boost::make_shared<boost::promise<nlohmann::json>>();
  boost::shared_future<nlohmann::json> f = p->get_future();
  m_amf_app->store_promise(promise_id, p);
  Logger::amf_server().debug("Promise ID generated %d", promise_id);

  // Handle the policyAssocitionTerminationRequestNotification in amf_app
  std::shared_ptr<itti_sbi_am_policy_association_termination_notification>
      itti_msg = std::make_shared<
          itti_sbi_am_policy_association_termination_notification>(
          TASK_AMF_SBI, TASK_AMF_APP, promise_id);

  itti_msg->promise_id               = promise_id;
  itti_msg->supi                     = ue_context_id;
  itti_msg->termination_notification = termination_notification;

  int ret = itti_inst->send_msg(itti_msg);
  if (0 != ret) {
    Logger::amf_server().error(
        "Could not send ITTI message %s to task TASK_AMF_APP",
        itti_msg->get_msg_name());
  }

  // Wait for the response available and process accordingly
  std::optional<nlohmann::json> result_opt = std::nullopt;
  oai::utils::utils::wait_for_result(f, result_opt);

  if (result_opt.has_value()) {
    Logger::amf_server().debug("Got result for promise ID %d", promise_id);
    nlohmann::json result = result_opt.value();
    // process data
    uint32_t http_response_code = 0;
    nlohmann::json json_data    = {};

    if (result.find(kSbiResponseHttpResponseCode) != result.end()) {
      http_response_code = result[kSbiResponseHttpResponseCode].get<int>();
    }

    if (http_response_code == oai::common::sbi::http_status_code::OK) {
      if (result.find(kSbiResponseJsonData) != result.end()) {
        json_data = result[kSbiResponseJsonData];
      }

      h.emplace("content-type", header_value{"application/json"});
      res.write_head(http_response_code);
      res.end(json_data.dump().c_str());

    } else {
      // Problem details
      if (result.find("ProblemDetails") != result.end()) {
        json_data = result["ProblemDetails"];
      }

      h.emplace("content-type", header_value{"application/problem+json"});
      res.write_head(http_response_code);
      res.end(json_data.dump().c_str());
    }

  } else {
    send_response(res, oai::common::sbi::http_status_code::GATEWAY_TIMEOUT);
  }
  // Remove the promise from the list since the result is processed or not
  // available
  amf_app_inst->remove_promise(promise_id);
}

//------------------------------------------------------------------------------
void amf_http2_server::nudm_sdm_notification_handler(
    const std::string& supi,
    const oai::_3gpp::model::ModificationNotification& notification,
    const response& res) {
  Logger::amf_server().debug(
      "Receive a Nudm_SDM_Notification for SUPI %s, handling...", supi.c_str());
  header_map h;

  // Generate a promise and associate this promise to the ITTI message
  uint32_t promise_id = {};
  boost::shared_ptr<boost::promise<nlohmann::json>> p =
      boost::make_shared<boost::promise<nlohmann::json>>();
  boost::shared_future<nlohmann::json> f = p->get_future();
  m_amf_app->store_promise(promise_id, p);
  Logger::amf_server().debug("Promise ID generated %d", promise_id);

  // Forward the notification to AMF app via ITTI
  std::shared_ptr<itti_sbi_nudm_sdm_notification> itti_msg =
      std::make_shared<itti_sbi_nudm_sdm_notification>(
          TASK_AMF_SBI, TASK_AMF_APP, promise_id);

  itti_msg->promise_id   = promise_id;
  itti_msg->supi         = supi;
  itti_msg->notification = notification;

  int ret = itti_inst->send_msg(itti_msg);
  if (0 != ret) {
    Logger::amf_server().error(
        "Could not send ITTI message %s to task TASK_AMF_APP",
        itti_msg->get_msg_name());
  }

  // Wait for the response available and process accordingly
  std::optional<nlohmann::json> result_opt = std::nullopt;
  oai::utils::utils::wait_for_result(f, result_opt);

  if (result_opt.has_value()) {
    Logger::amf_server().debug("Got result for promise ID %d", promise_id);
    nlohmann::json result = result_opt.value();

    uint32_t http_response_code = 0;
    if (result.find(kSbiResponseHttpResponseCode) != result.end()) {
      http_response_code = result[kSbiResponseHttpResponseCode].get<int>();
    }

    if (http_response_code == oai::common::sbi::http_status_code::NO_CONTENT) {
      res.write_head(http_response_code);
      res.end();
    } else {
      // Problem details or other status
      nlohmann::json json_data = {};
      if (result.find(kSbiResponseJsonData) != result.end()) {
        json_data = result[kSbiResponseJsonData];
      }
      h.emplace("content-type", header_value{"application/problem+json"});
      res.write_head(http_response_code, h);
      res.end(json_data.dump().c_str());
    }
  } else {
    send_response(res, oai::common::sbi::http_status_code::GATEWAY_TIMEOUT);
  }
  // Remove the promise from the list since the result is processed or not
  // available
  amf_app_inst->remove_promise(promise_id);
}

//------------------------------------------------------------------------------
void amf_http2_server::provide_domain_selection_info_handler(
    const std::string& ue_context_id,
    const oai::_3gpp::model::UeContextInfoClass& ue_context_info_class,
    const response& res) {
  Logger::amf_server().debug(
      "Receive an Provide Domain Selection Info request, handling...");
  header_map h;

  // Generate a promise and associate this promise to the ITTI message
  uint32_t promise_id = {};
  boost::shared_ptr<boost::promise<nlohmann::json>> p =
      boost::make_shared<boost::promise<nlohmann::json>>();
  boost::shared_future<nlohmann::json> f = p->get_future();
  m_amf_app->store_promise(promise_id, p);
  Logger::amf_server().debug("Promise ID generated %d", promise_id);

  // Handle the request in amf_app
  auto itti_msg = std::make_shared<itti_sbi_provide_domain_selection_info>(
      TASK_AMF_SBI, TASK_AMF_APP, promise_id);

  itti_msg->promise_id            = promise_id;
  itti_msg->ue_context_id         = ue_context_id;
  itti_msg->ue_context_info_class = ue_context_info_class;

  int ret = itti_inst->send_msg(itti_msg);
  if (0 != ret) {
    Logger::amf_server().error(
        "Could not send ITTI message %s to task TASK_AMF_APP",
        itti_msg->get_msg_name());
  }

  // Wait for the response available and process accordingly
  std::optional<nlohmann::json> result_opt = std::nullopt;
  oai::utils::utils::wait_for_result(f, result_opt);

  if (result_opt.has_value()) {
    Logger::amf_server().debug("Got result for promise ID %d", promise_id);
    nlohmann::json result = result_opt.value();
    // process data
    uint32_t http_response_code = 0;
    nlohmann::json json_data    = {};

    if (result.find(kSbiResponseHttpResponseCode) != result.end()) {
      http_response_code = result[kSbiResponseHttpResponseCode].get<int>();
    }

    if (http_response_code == oai::common::sbi::http_status_code::OK) {
      if (result.find(kSbiResponseJsonData) != result.end()) {
        json_data = result[kSbiResponseJsonData];
      }

      h.emplace("content-type", header_value{"application/json"});
      res.write_head(http_response_code);
      res.end(json_data.dump().c_str());

    } else {
      // Problem details
      if (result.find("ProblemDetails") != result.end()) {
        json_data = result["ProblemDetails"];
      }

      h.emplace("content-type", header_value{"application/problem+json"});
      res.write_head(http_response_code);
      res.end(json_data.dump().c_str());
    }

  } else {
    send_response(res, oai::common::sbi::http_status_code::GATEWAY_TIMEOUT);
  }
  // Remove the promise from the list since the result is processed or not
  // available
  amf_app_inst->remove_promise(promise_id);
}

//------------------------------------------------------------------------------
void amf_http2_server::provide_location_info_handler(
    const std::string& ue_context_id,
    const oai::_3gpp::model::RequestLocInfo& request_loc_info,
    const response& res) {
  Logger::amf_server().debug(
      "Receive an Provide Location Info request, handling...");
  header_map h;

  // Generate a promise and associate this promise to the ITTI message
  uint32_t promise_id = {};
  boost::shared_ptr<boost::promise<nlohmann::json>> p =
      boost::make_shared<boost::promise<nlohmann::json>>();
  boost::shared_future<nlohmann::json> f = p->get_future();
  m_amf_app->store_promise(promise_id, p);
  Logger::amf_server().debug("Promise ID generated %d", promise_id);

  // Handle the request in amf_app
  auto itti_msg = std::make_shared<itti_sbi_provide_location_info>(
      TASK_AMF_SBI, TASK_AMF_APP, promise_id);

  itti_msg->promise_id       = promise_id;
  itti_msg->ue_context_id    = ue_context_id;
  itti_msg->request_loc_info = request_loc_info;

  int ret = itti_inst->send_msg(itti_msg);
  if (0 != ret) {
    Logger::amf_server().error(
        "Could not send ITTI message %s to task TASK_AMF_APP",
        itti_msg->get_msg_name());
  }

  // Wait for the response available and process accordingly
  std::optional<nlohmann::json> result_opt = std::nullopt;
  oai::utils::utils::wait_for_result(f, result_opt);

  if (result_opt.has_value()) {
    Logger::amf_server().debug("Got result for promise ID %d", promise_id);
    nlohmann::json result = result_opt.value();
    // process data
    uint32_t http_response_code = 0;
    nlohmann::json json_data    = {};

    if (result.find(kSbiResponseHttpResponseCode) != result.end()) {
      http_response_code = result[kSbiResponseHttpResponseCode].get<int>();
    }

    if (http_response_code == oai::common::sbi::http_status_code::OK) {
      if (result.find(kSbiResponseJsonData) != result.end()) {
        json_data = result[kSbiResponseJsonData];
      }

      h.emplace("content-type", header_value{"application/json"});
      res.write_head(http_response_code);
      res.end(json_data.dump().c_str());

    } else {
      // Problem details
      if (result.find("ProblemDetails") != result.end()) {
        json_data = result["ProblemDetails"];
      }

      h.emplace("content-type", header_value{"application/problem+json"});
      res.write_head(http_response_code);
      res.end(json_data.dump().c_str());
    }

  } else {
    send_response(res, oai::common::sbi::http_status_code::GATEWAY_TIMEOUT);
  }
  // Remove the promise from the list since the result is processed or not
  // available
  amf_app_inst->remove_promise(promise_id);
}

//------------------------------------------------------------------------------
void amf_http2_server::stop() {
  server.stop();
  while (running_server) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  Logger::amf_server().info("HTTP2 server should be fully stopped");
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
}

//------------------------------------------------------------------------------
void amf_http2_server::send_response(
    const response& res, uint32_t response_code) {
  // SBI-14 — attach a minimal application/problem+json ProblemDetails body on
  // error responses (4xx/5xx) per TS 29.500 §5.2.7, so peer NFs receive a
  // structured error instead of an empty body. Success (2xx/3xx) responses keep
  // their previous empty-body behavior unchanged. TODO(spec): the full
  // mandatory ProblemDetails schema (canonical type URIs + per-service cause
  // enums) is pending TS 29.500/29.518 — see helper/sbi_problem_details.hpp.
  if (response_code >= 400) {
    const nlohmann::json body =
        oai::amf::sbi::build_problem_details(response_code);
    header_map h;
    h.emplace("content-type", header_value{"application/problem+json", false});
    res.write_head(response_code, h);
    res.end(body.dump().c_str());
    return;
  }
  res.write_head(response_code);
  res.end();
}
