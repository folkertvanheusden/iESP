#if defined(ESP32) || defined(RP2040W) || defined(TEENSY4_1)
#include <Arduino.h>
#if !defined(TEENSY4_1)
#include <WiFi.h>
#endif
#endif
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <unistd.h>
#if !defined(RP2040W) && !defined(TEENSY4_1) && !defined(__MINGW32__)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#endif
#include <sys/types.h>

#include "iscsi-pdu.h"
#include "log.h"
#include "server.h"
#include "utils.h"


extern std::atomic_bool stop;

server::server(scsi *const s, com *const c, iscsi_stats_t *is, const std::string & target_name, const bool digest_chk, const std::optional<std::pair<std::string, std::string> > & auth_in):
	s(s),
	c(c),
	is(is),
	target_name(target_name),
	digest_chk(digest_chk),
	auth(auth_in)
{
}

server::~server()
{
#if !defined(ARDUINO) && !defined(NDEBUG)
	DOLOG(logging::ll_info, "~server()", "-", "iSCSI opcode usage counts:");
	for(int opcode=0; opcode<64; opcode++) {
		auto     descr   = pdu_opcode_to_string(iscsi_pdu_bhs::iscsi_bhs_opcode(opcode));
		uint64_t u_count = cmd_use_count[opcode];

		if (descr.has_value() || u_count > 0)
			DOLOG(logging::ll_info, "~server()", "-", "  %02x: %" PRIu64 " (%s)", opcode, u_count, descr.has_value() ? descr.value().c_str() : "?");
	}
#endif
}

std::tuple<iscsi_pdu_bhs *, iscsi_fail_reason, uint64_t> server::receive_pdu(com_client *const cc, session *const ses, const std::optional<std::pair<std::string, std::string> > with_chap)
{
	uint8_t pdu[48] { };
	if (auto rc = cc->recv(pdu, sizeof pdu); rc != com_client::OK) {
		if (rc == com_client::RESET)
			DOLOG(logging::ll_info, "server::receive_pdu", cc->get_endpoint_name(), "PDU receive error");
		return { nullptr, IFR_CONNECTION, 0 };
	}

	uint64_t tx_start { get_micros() };

	ses->add_bytes_rx(sizeof pdu);
	is->iscsiSsnRxDataOctets += sizeof pdu;

	iscsi_pdu_bhs bhs(ses);
	if (bhs.set(pdu, sizeof pdu) == false) {
		DOLOG(logging::ll_debug, "server::receive_pdu", cc->get_endpoint_name(), "BHS validation error");
		return { nullptr, IFR_INVALID_FIELD, tx_start };
	}

#if defined(ESP32) || defined(RP2040W)
//	slow!
//	Serial.print(millis());
//	Serial.print(' ');
//	Serial.println(pdu_opcode_to_string(bhs.get_opcode()).c_str());
#else
	auto  descr = pdu_opcode_to_string(iscsi_pdu_bhs::iscsi_bhs_opcode(bhs.get_opcode()));
	DOLOG(logging::ll_debug, "server::receive_pdu", cc->get_endpoint_name(), "opcode: %02xh / %s", bhs.get_opcode(), descr.has_value() ? descr.value().c_str() : "?");
#endif

	iscsi_pdu_bhs    *pdu_obj    = nullptr;
	iscsi_fail_reason pdu_error  = IFR_OK;
	bool              has_digest = true;
	auto              opcode     = bhs.get_opcode();
#if !defined(ARDUINO) && !defined(NDEBUG)
	cmd_use_count[opcode]++;
#endif

	bool limited_pdus { opcode == iscsi_pdu_bhs::iscsi_bhs_opcode::o_login_req || opcode == iscsi_pdu_bhs::iscsi_bhs_opcode::o_text_req };
	if (ses->get_chap_state() != auth_success && limited_pdus == false)
	{
		DOLOG(logging::ll_warning, "server::receive_pdu", cc->get_endpoint_name(), "invalid PDU when not in operational mode (opcode: 0x%02x)", opcode);
		return { nullptr, IFR_MISC, 0 };
	}

	switch(opcode) {
		case iscsi_pdu_bhs::iscsi_bhs_opcode::o_login_req:
			pdu_obj = new iscsi_pdu_login_request(ses, with_chap);
			has_digest = false;
			break;
		case iscsi_pdu_bhs::iscsi_bhs_opcode::o_scsi_cmd:
			pdu_obj = new iscsi_pdu_scsi_cmd(ses);
			break;
		case iscsi_pdu_bhs::iscsi_bhs_opcode::o_nop_out:
			pdu_obj = new iscsi_pdu_nop_out(ses);
			break;
		case iscsi_pdu_bhs::iscsi_bhs_opcode::o_text_req:
			pdu_obj = new iscsi_pdu_text_request(ses);
			break;
		case iscsi_pdu_bhs::iscsi_bhs_opcode::o_logout_req:
			pdu_obj = new iscsi_pdu_logout_request(ses);
			break;
		case iscsi_pdu_bhs::iscsi_bhs_opcode::o_r2t:
			pdu_obj = new iscsi_pdu_scsi_r2t(ses);
			break;
		case iscsi_pdu_bhs::iscsi_bhs_opcode::o_scsi_taskman:
			pdu_obj = new iscsi_pdu_taskman_request(ses);
			break;
		case iscsi_pdu_bhs::iscsi_bhs_opcode::o_scsi_data_out:
			pdu_obj = new iscsi_pdu_scsi_data_out(ses);
			break;
		default:
			DOLOG(logging::ll_error, "server::receive_pdu", cc->get_endpoint_name(), "opcode %02xh not implemented", bhs.get_opcode());
			pdu_obj = new iscsi_pdu_bhs(ses);
			pdu_error = IFR_INVALID_COMMAND;
			break;
	}

	if (pdu_obj) {
		bool ok = true;

		if (pdu_obj->set(pdu, sizeof pdu) == false) {
			ok = false;
			DOLOG(logging::ll_debug, "server::receive_pdu", cc->get_endpoint_name(), "initialize PDU: validation failed");
		}

		if (ok) {
			if (auto csn = pdu_obj->get_cmd_sn_opt(); csn.has_value() && pdu_obj->get_I_flag() == false) {
				auto exp_cmd_sn = ses->get_exp_cmd_sn();
				if (exp_cmd_sn + MAX_MSG_DEPTH <= csn.value() || csn.value() < exp_cmd_sn) {
					DOLOG(logging::ll_error, "server::receive_pdu", cc->get_endpoint_name(), "CmdSN (%d) out of range (%d...%d)",
							csn.value(), exp_cmd_sn, exp_cmd_sn + MAX_MSG_DEPTH);
					ok = false;
					pdu_error = IFR_INVALID_SN;
				}
			}
		}

		if (ok) {
			if (auto csn = pdu_obj->get_cmd_sn_opt(); csn.has_value()) {
				if (opcode == iscsi_pdu_bhs::iscsi_bhs_opcode::o_login_req)
					ses->init_cmd_sn(csn.value());
				else
					ses->ack_cmd_sn(csn.value(), pdu_obj->get_I_flag());
			}
		}

		if (bhs.get_opcode() == iscsi_pdu_bhs::iscsi_bhs_opcode::o_login_req) {
			if (ok)
				is->iscsiTgtLoginAccepts++;

			auto initiator = reinterpret_cast<iscsi_pdu_login_request *>(pdu_obj)->get_initiator();
			if (initiator.has_value()) {
#ifdef ESP32
				Serial.print(F("Initiator: "));
				Serial.println(initiator.value().c_str());
#else
				DOLOG(logging::ll_debug, "server::receive_pdu", cc->get_endpoint_name(), "initiator: %s", initiator.value().c_str());
#endif
			}
		}

		if (ok && bhs.get_opcode() == iscsi_pdu_bhs::iscsi_bhs_opcode::o_logout_req)
			is->iscsiTgtLogoutNormals++;

		auto incoming_crc32c = crc32_0x11EDC6F41(pdu, sizeof pdu, { });

		size_t ahs_len = pdu_obj->get_ahs_length();
		if (ahs_len) {
			DOLOG(logging::ll_debug, "server::receive_pdu", cc->get_endpoint_name(), "read %zu ahs bytes", ahs_len);

			uint8_t *ahs_temp = new uint8_t[ahs_len]();
			if (auto rc = cc->recv(ahs_temp, ahs_len); rc != com_client::OK) {
				ok = false;
				pdu_error = IFR_CONNECTION;
				if (rc == com_client::RESET)
					DOLOG(logging::ll_info, "server::receive_pdu", cc->get_endpoint_name(), "AHS receive error");
			}
			else {
				pdu_obj->set_ahs_segment({ ahs_temp, ahs_len });
			}
			incoming_crc32c = crc32_0x11EDC6F41(ahs_temp, ahs_len, incoming_crc32c.second);
			delete [] ahs_temp;

			ses->add_bytes_rx(ahs_len);
			is->iscsiSsnRxDataOctets += ahs_len;
		}

		if (ses->get_header_digest() && has_digest) {
			uint32_t remote_header_digest = 0;

			if (auto rc = cc->recv(reinterpret_cast<uint8_t *>(&remote_header_digest), sizeof remote_header_digest); rc != com_client::OK) {
				ok = false;
				pdu_error = IFR_CONNECTION;
				if (rc == com_client::RESET)
					DOLOG(logging::ll_info, "server::receive_pdu", cc->get_endpoint_name(), "header digest receive error");
			}
			else {
				// verify digest
				if (remote_header_digest != incoming_crc32c.first && digest_chk) {
					ok        = false;
					pdu_error = IFR_DIGEST;
					DOLOG(logging::ll_info, "server::receive_pdu", cc->get_endpoint_name(), "header digest mismatch: received=%08x, calculated=%08x", remote_header_digest, incoming_crc32c.first);
				}

				is->iscsiSsnRxDataOctets += sizeof remote_header_digest;
			}
		}

		size_t data_length = pdu_obj->get_data_length();
		if (data_length > MAX_DATA_SEGMENT_SIZE) {
			DOLOG(logging::ll_debug, "server::receive_pdu", cc->get_endpoint_name(), "initiator is pushing too much data (%zu bytes, max is %u)", data_length, MAX_DATA_SEGMENT_SIZE);
			ok        = false;
			pdu_error = IFR_INVALID_FIELD;

			uint8_t temp[32];
			size_t temp_len = data_length;
			while(temp_len) {
				size_t to_get = std::min(temp_len, sizeof temp);
				if (auto rc = cc->recv(temp, to_get); rc != com_client::OK) {
					pdu_error = IFR_CONNECTION;
					if (rc == com_client::RESET)
						DOLOG(logging::ll_debug, "server::receive_pdu", cc->get_endpoint_name(), "data receive error");
					break;
				}
				temp_len -= to_get;
			}
		}
		else if (data_length) {
			size_t padded_data_length = (data_length + 3) & ~3;

			DOLOG(logging::ll_debug, "server::receive_pdu", cc->get_endpoint_name(), "read %zu data bytes (%zu with padding)", data_length, padded_data_length);

			uint8_t *data_temp = new uint8_t[padded_data_length]();
			if (auto rc = cc->recv(data_temp, padded_data_length); rc != com_client::OK) {
				ok = false;
				pdu_error = IFR_CONNECTION;
				if (rc == com_client::RESET)
					DOLOG(logging::ll_info, "server::receive_pdu", cc->get_endpoint_name(), "data receive error");
			}
			else {
				if (pdu_obj->set_data({ data_temp, data_length }) == false) {
					ok = false;
					DOLOG(logging::ll_warning, "server::receive_pdu", cc->get_endpoint_name(), "set_data returned error");
					pdu_error = IFR_MISC;
				}
			}
			std::pair<uint32_t, uint32_t> incoming_crc32c { };
			if (digest_chk)
				incoming_crc32c = crc32_0x11EDC6F41(data_temp, padded_data_length, { });
			delete [] data_temp;

			ses->add_bytes_rx(padded_data_length);
			is->iscsiSsnRxDataOctets += padded_data_length;

			if (ses->get_data_digest() && has_digest) {
				uint32_t remote_data_digest = 0;

				if (auto rc = cc->recv(reinterpret_cast<uint8_t *>(&remote_data_digest), sizeof remote_data_digest); rc != com_client::OK) {
					ok = false;
					pdu_error = IFR_CONNECTION;
					if (rc == com_client::RESET)
						DOLOG(logging::ll_info, "server::receive_pdu", cc->get_endpoint_name(), "data digest receive error");
				}
				else {
					// verify digest
					if (remote_data_digest != incoming_crc32c.first && digest_chk) {
						ok        = false;
						pdu_error = IFR_DIGEST;
						DOLOG(logging::ll_info, "server::receive_pdu", cc->get_endpoint_name(), "data digest mismatch: received=%08x, calculated=%08x", remote_data_digest, incoming_crc32c.first);
					}

					is->iscsiSsnRxDataOctets += sizeof remote_data_digest;
				}
			}
		}

		if (!ok) {
			DOLOG(logging::ll_debug, "server::receive_pdu", cc->get_endpoint_name(), "cannot return PDU");
			delete pdu_obj;
			pdu_obj = nullptr;
			if (pdu_error == IFR_OK)
				pdu_error = IFR_MISC;
		}
	}

	return { pdu_obj, pdu_error, tx_start };
}

iscsi_fail_reason server::push_response(com_client *const cc, session *const ses, iscsi_pdu_bhs *const pdu)
{
	auto opcode = pdu->get_opcode();

	iscsi_fail_reason ifr = IFR_OK;
	std::optional<iscsi_response_set> response_set;

	if (opcode == iscsi_pdu_bhs::iscsi_bhs_opcode::o_scsi_data_out) {
		auto     pdu_data_out = reinterpret_cast<iscsi_pdu_scsi_data_out *>(pdu);
		uint32_t offset       = pdu_data_out->get_BufferOffset();
		auto     data         = pdu_data_out->get_data();
		uint32_t transfer_tag = pdu_data_out->get_TTT();
		bool     F            = pdu_data_out->get_F();
		auto     session      = ses->get_r2t_session(transfer_tag);
		uint32_t data_sn      = pdu_data_out->get_DataSN();

		if (transfer_tag == 0xffffffff) {  // unsollicited data
			transfer_tag = pdu_data_out->get_Itasktag();
			session      = ses->get_r2t_session(transfer_tag);
		}
#if !defined(NDEBUG)
		if (session)
			DOLOG(logging::ll_debug, "server::push_response", cc->get_endpoint_name(), "R2T for SCSI opcode 0x%02x", session->scsi_opcode);
#endif

		uint32_t exp_data_sn  = ses->get_inc_datasn(transfer_tag);

		DOLOG(logging::ll_debug, "server::push_response", cc->get_endpoint_name(), "DATA-OUT, TT: %08x, F: %d, session: %d, offset: %u, has data: %u, DataSN/Exp: %x/%x", transfer_tag, F, session != nullptr, offset, data.has_value() ? data.value().second : 0, data_sn, exp_data_sn);

		if (session == nullptr) {
			DOLOG(logging::ll_debug, "server::push_response", cc->get_endpoint_name(), "DATA-OUT PDU references unknown TTT (%08x)", transfer_tag);
			return IFR_INVALID_FIELD;
		}
		else if (data.has_value() && data.value().second > 0) {
			auto block_size = s->get_block_size();
			DOLOG(logging::ll_debug, "server::push_response", cc->get_endpoint_name(), "writing %zu bytes to offset LBA %zu + offset %u => %zu (in bytes)", data.value().second, session->buffer_lba, offset, session->buffer_lba * block_size + offset);

			 if (offset % block_size) {
				DOLOG(logging::ll_info, "server::push_response", cc->get_endpoint_name(), "offset is not multiple of block size");
				return IFR_INVALID_FIELD;
			 }

			if (data.value().second % block_size) {
				DOLOG(logging::ll_info, "server::push_response", cc->get_endpoint_name(), "data size is not multiple of block size");
				return IFR_INVALID_FIELD;
			}

			uint64_t             lba = session->buffer_lba + offset / block_size;
			scsi::scsi_rw_result rc  = scsi::scsi_rw_result::rw_ok;

			if (session->is_write_same) {  // makes no sense to do this in R2T?
				uint32_t n_blocks = session->bytes_left / block_size;

				if (session->write_same_is_unmap) {
					rc = s->trim(ses->get_io_stats(), session->buffer_lba, n_blocks);
				}
				else {
					for(uint32_t i=0; i<n_blocks; i++) {
						rc = s->write(ses->get_io_stats(), lba + i, 1, data.value().first);
						if (rc != scsi::rw_ok)
							break;
					}
				}
			}
			else {
				rc = s->write(ses->get_io_stats(), lba, data.value().second / block_size, data.value().first);
			}

			if (rc != scsi::rw_ok) {
				DOLOG(logging::ll_info, "server::push_response", cc->get_endpoint_name(), "DATA-OUT problem writing to backend: %d", rc);
				return rc == scsi::rw_fail_locked ? IFR_LOCKING_ISSUE : IFR_IO_ERROR;
			}

			if (session->fua) {
				if (auto rc2 = s->sync(ses->get_io_stats()); rc2 != scsi::rw_ok) {
					DOLOG(logging::ll_error, "server::push_response", cc->get_endpoint_name(), "DATA-OUT problem syncing data");
					return rc2 == scsi::rw_fail_locked ? IFR_LOCKING_ISSUE : IFR_IO_ERROR;
				}
			}

			session->bytes_done += data.value().second;
			session->bytes_left -= data.value().second;
		}

		if (F == false) {
			DOLOG(logging::ll_debug, "server::push_response", cc->get_endpoint_name(), "F = 0");
			return IFR_OK;
		}

		// create response
		DOLOG(logging::ll_debug, "server::push_response", cc->get_endpoint_name(), "end of batch");

		iscsi_pdu_scsi_cmd response(ses);
		if (response.set(session->PDU_initiator.data, session->PDU_initiator.n) == false) {
			DOLOG(logging::ll_error, "server::push_response", cc->get_endpoint_name(), "response.set failed");
			return IFR_MISC;
		}
		response_set = response.get_response(s, session->bytes_left);

		if (session->bytes_left == 0) {
			DOLOG(logging::ll_debug, "server::push_response", cc->get_endpoint_name(), "end of task");

			ses->remove_r2t_session(transfer_tag);
			ses->end_task(transfer_tag);  // ITT specific?
		}
		else {
			DOLOG(logging::ll_debug, "server::push_response", cc->get_endpoint_name(), "ask for more (%u bytes left)", session->bytes_left);
			// send 0x31 for range
			iscsi_pdu_scsi_cmd temp(ses);
			temp.set(session->PDU_initiator.data, session->PDU_initiator.n);

			auto *response = new iscsi_pdu_scsi_r2t(ses) /* 0x31 */;
			if (response->set(temp, transfer_tag, session->bytes_done, session->bytes_left) == false) {
				DOLOG(logging::ll_error, "server::push_response", cc->get_endpoint_name(), "response->set failed");
				delete response;
				return IFR_MISC;
			}

			response_set.value().responses.push_back(response);
		}
	}
	else {
		response_set = pdu->get_response(s);
	}

	if (response_set.has_value() == false) {
		DOLOG(logging::ll_warning, "server::push_response", cc->get_endpoint_name(), "no response from PDU");
		return IFR_MISC;
	}

	for(auto & pdu_out: response_set.value().responses) {
		DOLOG(logging::ll_debug, "server::push_response", cc->get_endpoint_name(), "Emitting \"%s\"", pdu_opcode_to_string(pdu_out->get_opcode()).value().c_str());

		for(auto & blobs: pdu_out->get()) {
			if (blobs.data == nullptr) {
				ifr = IFR_INVALID_FIELD;
				DOLOG(logging::ll_error, "server::push_response", cc->get_endpoint_name(), "PDU did not emit data bundle");
			}

			assert((blobs.n & 3) == 0);

			if (ifr == IFR_OK) {
				auto rc = cc->send(blobs.data, blobs.n);
				if (rc == com_client::OK) {
					ses->add_bytes_tx(blobs.n);
					is->iscsiSsnTxDataOctets += blobs.n;
				}
				else {
					ifr = IFR_CONNECTION;
					if (rc == com_client::RESET)
						DOLOG(logging::ll_info, "server::push_response", cc->get_endpoint_name(),
								"sending PDU to peer failed (%s)", strerror(errno));
				}
			}

			delete [] blobs.data;
		}

		delete pdu_out;
	}

	// e.g. for READ_xx (as buffering may be RAM-wise too costly (on microcontrollers)) -> DATA-IN
	if (response_set.value().to_stream.has_value()) {
		auto & stream_parameters = response_set.value().to_stream.value();

		iscsi_pdu_scsi_cmd reply_to(ses);
		auto temp = pdu->get_raw();
		reply_to.set(temp.data, temp.n);
		delete [] temp.data;

		DOLOG(logging::ll_debug, "server::push_response", cc->get_endpoint_name(), "SCSI: stream %u sectors starting at LBA %" PRIu64 ", iSCSI: %u", stream_parameters.n_sectors, stream_parameters.lba, reply_to.get_ExpDatLen());

#if defined(ARDUINO)
		uint64_t buffer_n    = std::max(uint32_t(MAX_DATA_SEGMENT_SIZE), get_free_heap_space() / 2);
#else
		uint64_t buffer_n    = MAX_DATA_SEGMENT_SIZE;
#endif

		uint32_t scsi_has    = stream_parameters.n_sectors * s->get_block_size();
		uint32_t iscsi_wants = reply_to.get_ExpDatLen();

		uint64_t current_lba = stream_parameters.lba;
		uint32_t offset      = 0;
		uint32_t offset_end  = std::min(scsi_has, iscsi_wants);

		if (offset_end == 0) {
                        auto *temp = new iscsi_pdu_scsi_response(ses) /* 0x21 */;

			std::optional<std::pair<residual, uint32_t> > residual_state;

                        if (scsi_has < iscsi_wants)
                                residual_state = { iSR_UNDERFLOW, iscsi_wants - scsi_has };
                        else if (scsi_has > iscsi_wants)
                                residual_state = { iSR_OVERFLOW,  scsi_has - iscsi_wants };

                        if (temp->set(reply_to, { }, residual_state, { }) == false) {
                                ifr = IFR_MISC;
                                DOLOG(logging::ll_warning, "server::push_response", cc->get_endpoint_name(), "iscsi_pdu_scsi_response::set returned error");
                        }

			auto out = temp->get()[0];

			auto rc_tx = cc->send(out.data, out.n);
			delete [] out.data;
			if (rc_tx != com_client::OK) {
				if (rc_tx == com_client::RESET)
					DOLOG(logging::ll_info, "server::push_response", cc->get_endpoint_name(), "problem sending %zu bytes", out.n);
				ifr = IFR_CONNECTION;
			}
			else {
				ses->add_bytes_tx(out.n);
				is->iscsiSsnTxDataOctets += out.n;
			}

			delete temp;
		}

		while(offset < offset_end) {
			uint64_t bytes_left  = offset_end - offset;
			uint32_t current_n   = std::min(uint64_t(ses->get_max_seg_len()), std::min(bytes_left, buffer_n));
			uint32_t is_n_blocks = current_n / s->get_block_size();
			bool     last_block  = offset + current_n == offset_end;

			std::optional<std::pair<residual, uint32_t> > has_residual;
			if (last_block) {
				if (scsi_has > iscsi_wants)
					has_residual = { iSR_OVERFLOW, scsi_has - iscsi_wants };
				else if (scsi_has < iscsi_wants)
					has_residual = { iSR_UNDERFLOW, iscsi_wants - scsi_has };
			}

			DOLOG(logging::ll_debug, "server::push_response", cc->get_endpoint_name(), "generating response for offset %u, n %u, lba: %" PRIu64, offset, current_n, current_lba);
			auto [ out, data_pointer ] = iscsi_pdu_scsi_data_in::gen_data_in_pdu(ses, reply_to, has_residual, offset, current_n, last_block);

			scsi::scsi_rw_result rc = scsi::rw_fail_general;

			if (current_n < s->get_block_size()) {
				uint8_t *temp_buffer = new uint8_t[s->get_block_size()]();
				rc = s->read(ses->get_io_stats(), current_lba, 1, temp_buffer);
				if (rc == scsi::rw_ok) {
					auto buffer_offset = offset % s->get_block_size();
					memcpy(data_pointer, &temp_buffer[buffer_offset], current_n);
				}
				delete [] temp_buffer;
			}
			else {
				rc = s->read(ses->get_io_stats(), current_lba, is_n_blocks, data_pointer);
			}

			if (rc != scsi::rw_ok) {
				delete [] out.data;
				DOLOG(logging::ll_error, "server::push_response", cc->get_endpoint_name(), "reading %u bytes failed: %d", current_n, rc);
				ifr = rc == scsi::rw_fail_locked ? IFR_LOCKING_ISSUE : IFR_IO_ERROR;
				break;
			}

			if (ses->get_data_digest()) {
				size_t   n_bytes = current_n;
				uint32_t crc32   = crc32_0x11EDC6F41(reinterpret_cast<const uint8_t *>(data_pointer), n_bytes, { }).first;
				memcpy(&data_pointer[n_bytes], &crc32, sizeof crc32);
			}

			auto rc_tx = cc->send(out.data, out.n);
			delete [] out.data;
			if (rc_tx != com_client::OK) {
				if (rc_tx == com_client::RESET)
					DOLOG(logging::ll_info, "server::push_response", cc->get_endpoint_name(),
							"problem sending %u bytes of block %" PRIu64 " to initiator", current_n, current_lba);
				ifr = IFR_CONNECTION;
				break;
			}

			offset      += current_n;
			current_lba += is_n_blocks;
			ses->add_bytes_tx(out.n);
			is->iscsiSsnTxDataOctets += out.n;
		}
	}

	DOLOG(logging::ll_debug, "server::push_response", "-", "---");

	return ifr;
}

bool server::is_active()
{
#if !defined(TEENSY4_1) && !defined(RP2040W)
	bool active = false;
	std::unique_lock<std::mutex> lck(threads_lock);
	for(auto &e: threads)
		active |= !*e.second;
#endif
	return active;
}

#if defined(WAVESHARE_ESP32_ETH)
extern void draw_user_count(const size_t n);
#endif

void server::handler()
{
	while(!stop) {
		com_client *cc = c->accept();
		if (cc == nullptr) {
			DOLOG(logging::ll_error, "server::handler", "-", "accept() failed");
			continue;
		}

#if !defined(TEENSY4_1) && !defined(RP2040W)
		threads_lock.lock();
		for(size_t i=0; i<threads.size();) {
			if (*threads.at(i).second) {
				DOLOG(logging::ll_debug, "server::handler", "-", "thread cleaned up");
				threads.at(i).first->join();
				delete threads.at(i).first;
				delete threads.at(i).second;
				threads.erase(threads.begin() + i);
			}
			else {
				i++;
			}
		}
#if defined(WAVESHARE_ESP32_ETH)
		draw_user_count(threads.size());
#endif
		threads_lock.unlock();

		std::atomic_bool *flag = new std::atomic_bool(false);

		std::thread *th = new std::thread([=, this]() {
#else
		active = true;
#endif
			std::string endpoint = cc->get_endpoint_name();

#if defined(ESP32) || defined(RP2040W) || defined(TEENSY4_1)
			Serial.printf("new session with %s\r\n", endpoint.c_str());
#else
			DOLOG(logging::ll_info, "server::handler", "-", "new session with %s", endpoint.c_str());
#endif
			auto           prev_output  = get_millis();
			unsigned long  busy         = 0;
			constexpr long interval     = 5000;
			session       *ses          = new session(cc, target_name, digest_chk);
			bool           ok           = true;
			int            fail_counter = 0;
			auto           block_size   = s->get_block_size();

			ses->set_block_size(block_size);

			do {
				auto           incoming = receive_pdu(cc, ses, auth);
				iscsi_pdu_bhs *pdu      = std::get<0>(incoming);

				is->iscsiSsnCmdPDUs++;

				iscsi_fail_reason ifr = std::get<1>(incoming);
				if (ifr == IFR_OK) {
					ifr = push_response(cc, ses, pdu);
					if (ifr != IFR_OK)
						is->iscsiInstSsnFailures++;
				}

				if (ifr != IFR_OK && ifr != IFR_CONNECTION) {  // something wrong with the received PDU?
					DOLOG(logging::ll_debug, "server::handler", endpoint, "invalid PDU");

					std::optional<blob_t>  reject;
					std::optional<uint8_t> reason;

					if (ifr == IFR_INVALID_FIELD || ifr == IFR_MISC || ifr == IFR_INVALID_SN) {
						DOLOG(logging::ll_info, "server::handler", ses->get_endpoint_name(), "INVALID FIELD(/SN)/MISC (%d)", ifr);
						is->iscsiInstSsnFormatErrors++;
						reason = 0x09;  // invalid pdu field
					}
					else if (ifr == IFR_PROTOCOL_ERROR) {
						DOLOG(logging::ll_info, "server::handler", ses->get_endpoint_name(), "protocol error");
						is->iscsiInstSsnFormatErrors++;
						reason = 0x04;  // protocol error
					}
					else if (ifr == IFR_IO_ERROR) {
						if (pdu) {
							auto *temp = new iscsi_pdu_scsi_response(ses) /* 0x21 */;

							if (temp->set(*reinterpret_cast<iscsi_pdu_scsi_cmd *>(pdu), s->error_read_error(), { }, 0x09) == false) {
								// do not override ifr: IO error is far more important than any other error
								DOLOG(logging::ll_info, "server::handler", ses->get_endpoint_name(), "iscsi_pdu_scsi_response::set returned error");
							}

							reject = temp->get()[0];
							delete temp;
						}
						else {
							DOLOG(logging::ll_info, "server::handler", ses->get_endpoint_name(), "No PDU to respond to");
						}
					}
					else if (ifr == IFR_DIGEST) {
						is->iscsiInstSsnDigestErrors++;
						reason = 0x02;  // data (digest) error
					}
					else if (ifr == IFR_INVALID_COMMAND)
						reason = 0x05;  // command not supported
					else if (ifr == IFR_LOCKING_ISSUE)
						reason = 0x18;  // reservation conflict
					else {
						DOLOG(logging::ll_error, "server::handler", endpoint, "internal error, IFR %d not known", ifr);
					}

					if (reject.has_value() == false && ifr != IFR_INVALID_SN) {
						if (pdu) {
							reject = generate_reject_pdu(*pdu, reason);
							if (reject.has_value() == false)
								DOLOG(logging::ll_error, "server::handler", endpoint, "cannot generate reject PDU");
						}
						else {
							DOLOG(logging::ll_info, "server::handler", ses->get_endpoint_name(), "Unhandled error situation with no PDU to respond to");
						}
					}

					if (reject.has_value()) {
						auto rc = cc->send(reject.value().data, reject.value().n);
						delete [] reject.value().data;
						if (rc != com_client::OK) {
							if (rc == com_client::RESET)
								DOLOG(logging::ll_error, "server::handler", endpoint, "cannot transmit reject PDU");
							ok = false;
						}
						else {
							is->iscsiSsnTxDataOctets += reject.value().n;
							DOLOG(logging::ll_debug, "server::handler", endpoint, "transmitted reject PDU");
						}
					}
				}

				delete pdu;

				if (ifr == IFR_OK)
					fail_counter = 0;
				else {
					ses->inc_error_count();

					fail_counter++;
					if (fail_counter >= 32) {
						ok = false;
						DOLOG(logging::ll_info, "server::handler", endpoint, "disconnecting because of too many consecutive errors");
					}
				}

				if (ses->get_chap_state() == auth_failed) {
					DOLOG(logging::ll_debug, "server::handler", endpoint, "auth failed");
					ok = false;
				}

				if (ifr == IFR_CONNECTION) {
					DOLOG(logging::ll_debug, "server::handler", endpoint, "disconnected");
					ok = false;
				}

				auto tx_start = std::get<2>(incoming);
				auto tx_end   = get_micros();
				busy += tx_end - tx_start;

				auto now  = get_millis();
				auto took = now - prev_output;
				if (took >= interval) {
					prev_output = now;
					double                  dtook = took / 1000.;
					double                  dkB   = dtook * 1024;
					const io_stats_t *const is    = ses->get_io_stats();

					DOLOG(logging::ll_info, "server::handler", endpoint,
						"IOPS: %.2f "
						"send: %.2f kB/s, recv: %.2f kB/s, "
						"written: %.2f kB/s, read: %.2f kB/s, "
						"syncs: %.2f/s, unmapped: %.2f kB/s, "
						"io-wait: %.2f%%, "
						"load: %.2f%%, errors: %u, mem: %u",
						is->get_n_iops() / dtook,
						ses->get_bytes_tx() / dkB, ses->get_bytes_rx() / dkB,
						is->bytes_written / dkB, is->bytes_read / dkB,
						is->n_syncs / dtook, is->blocks_trimmed * block_size / 1024 / 1024 / dtook,
						is->io_wait * 100 / (took * 1000),  // io_wait is in uS
						busy * 0.1 / took, ses->get_error_count(), get_free_heap_space());

					ses->reset_bytes_rx();
					ses->reset_bytes_tx();
					ses->reset_io_stats();
					busy = 0;
				}
			}
			while(ok);
#if defined(ESP32)
			Serial.printf("session finished: %d\r\n", WiFi.status());
#else
			DOLOG(logging::ll_debug, "server::handler", endpoint, "session finished");
#endif

			s->sync(ses->get_io_stats());
			if (s->locking_status() == scsi::l_locked) {
				DOLOG(logging::ll_debug, "server::handler", endpoint, "unlocking device");
				s->unlock_device();
			}

			delete cc;
			delete ses;

#if !defined(TEENSY4_1) && !defined(RP2040W)
			*flag = true;
		});

		threads_lock.lock();
		threads.push_back({ th, flag });
#if defined(WAVESHARE_ESP32_ETH)
		draw_user_count(threads.size());
#endif
		threads_lock.unlock();
#else
		active = false;
#endif

#if defined(ESP32)
		Serial.printf("Heap space: %u\r\n", get_free_heap_space());
#endif
	}

#if !defined(TEENSY4_1) && !defined(RP2040W)
	threads_lock.lock();
	for(auto &e: threads) {
		if (e.second) {
			e.first->join();
			delete e.first;
			delete e.second;
		}
	}
	threads_lock.unlock();
#endif
}
