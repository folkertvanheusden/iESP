#include <cassert>
#include <cstring>
#include <stdexcept>
#include <vector>

#include "iscsi.h"
#include "iscsi-pdu.h"
#include "log.h"
#include "random.h"
#include "scsi.h"
#include "utils.h"


std::optional<std::string> pdu_opcode_to_string(const iscsi_pdu_bhs::iscsi_bhs_opcode opcode)
{
	switch(opcode) {
		case iscsi_pdu_bhs::iscsi_bhs_opcode::o_nop_out:       return "I: NOP-Out";
		case iscsi_pdu_bhs::iscsi_bhs_opcode::o_scsi_cmd:      return "I: SCSI Command (encapsulates a SCSI Command Descriptor Block)";
		case iscsi_pdu_bhs::iscsi_bhs_opcode::o_scsi_taskman:  return "I: SCSI Task Management function request";
		case iscsi_pdu_bhs::iscsi_bhs_opcode::o_login_req:     return "I: Login Request";
		case iscsi_pdu_bhs::iscsi_bhs_opcode::o_text_req:      return "I: Text Request";
		case iscsi_pdu_bhs::iscsi_bhs_opcode::o_scsi_data_out: return "I: SCSI Data-Out (for WRITE operations)";
		case iscsi_pdu_bhs::iscsi_bhs_opcode::o_logout_req:    return "I: Logout Request";
		case iscsi_pdu_bhs::iscsi_bhs_opcode::o_snack_req:     return "I: SNACK Request";
		case iscsi_pdu_bhs::iscsi_bhs_opcode::o_nop_in:        return "T: NOP-In";
		case iscsi_pdu_bhs::iscsi_bhs_opcode::o_scsi_resp:     return "T: SCSI Response - contains SCSI status and possibly sense information or other response information.";
		case iscsi_pdu_bhs::iscsi_bhs_opcode::o_scsi_taskmanr: return "T: SCSI Task Management function response";
		case iscsi_pdu_bhs::iscsi_bhs_opcode::o_login_resp:    return "T: Login Response";
		case iscsi_pdu_bhs::iscsi_bhs_opcode::o_text_resp:     return "T: Text Response";
		case iscsi_pdu_bhs::iscsi_bhs_opcode::o_scsi_data_in:  return "T: SCSI Data-In - for READ operations";
		case iscsi_pdu_bhs::iscsi_bhs_opcode::o_logout_resp:   return "T: Logout Response";
		case iscsi_pdu_bhs::iscsi_bhs_opcode::o_r2t:           return "T: Ready To Transfer (R2T) - sent by target when it is ready to receive data";
		case iscsi_pdu_bhs::iscsi_bhs_opcode::o_async_msg:     return "T: Asynchronous Message - sent by target to indicate certain special conditions";
		case iscsi_pdu_bhs::iscsi_bhs_opcode::o_reject:        return "T: Reject";
	}

	return std::nullopt;
}

/*--------------------------------------------------------------------------*/
// BHS

iscsi_pdu_bhs::iscsi_pdu_bhs(session *const ses): ses(ses)
{
	assert(sizeof(*bhs) == 48);

	*bhs = { };
}

iscsi_pdu_bhs::~iscsi_pdu_bhs()
{
	for(auto & ahs : ahs_list)
		delete ahs;

	delete [] data.first;
}

std::vector<blob_t> iscsi_pdu_bhs::get_helper(const void *const header, const uint8_t *const data, const size_t data_len, const bool allow_digest) const
{
	size_t                  header_size   = sizeof(__bhs__);
	assert(header_size == 48);
	size_t                  out_size      = header_size;
	std::optional<uint32_t> header_digest;
	size_t                  header_digest_offset = header_size;
	assert(header_digest_offset == 48);
	size_t                  data_offset          = 0;
	size_t                  data_digest_offset   = 0;
	size_t                  data_padded_length   = 0;
	size_t                  digest_length = sizeof(uint32_t);

	if (ses->get_header_digest() && allow_digest) {
		uint32_t crc32 = crc32_0x11EDC6F41(reinterpret_cast<const uint8_t *>(header), header_size, { }).first;
		out_size += digest_length;
		header_digest = crc32;
	}

	data_offset        = out_size;
	data_padded_length = (data_len + 3) & ~3;
	out_size          += data_padded_length;
	data_digest_offset = out_size;
	if (ses->get_data_digest() && allow_digest && data_len > 0)
		out_size += digest_length;

	uint8_t *out = new uint8_t[out_size];

	memcpy(&out[0], header, header_size);
	if (header_digest.has_value())
		memcpy(&out[header_digest_offset], &header_digest.value(), digest_length);
	if (data_len > 0) {
		if (ses->get_data_digest() && allow_digest) {
			memset(&out[out_size] - (4 /* data padding */ + digest_length), 0x00, 4);  // make sure padding is 0x00
			memcpy(&out[data_offset], data, data_len);

			uint32_t data_digest = crc32_0x11EDC6F41(&out[data_offset], data_padded_length, { }).first;
			memcpy(&out[data_digest_offset], &data_digest, digest_length);
		}
		else {
			memset(&out[out_size - 4 /* data padding */], 0x00, 4);
			memcpy(&out[data_offset], data, data_len);
		}
	}

	std::vector<blob_t> out_vector;
	out_vector.push_back({ out, out_size });
	return out_vector;
}

bool iscsi_pdu_bhs::set(const uint8_t *const in, const size_t n)
{
	if (n != 48)
		return false;

	memcpy(pdu_bytes, in, n);

	// TODO validate against session

	return true;
}

bool iscsi_pdu_bhs::set_ahs_segment(std::pair<const uint8_t *, size_t> ahs_in)
{
	size_t offset = 0;

	while(offset + 3 < ahs_in.second) {
		size_t ahs_length = (ahs_in.first[offset + 0] << 8) | ahs_in.first[offset + 1];
		if (offset + 3 + ahs_length > ahs_in.second || ahs_length == 0)
			break;

		if (ahs_length > 0) {
			iscsi_pdu_ahs *instance = new iscsi_pdu_ahs();
			if (instance->set(&ahs_in.first[offset], ahs_length) == false) {
				delete instance;
				break;
			}

			ahs_list.push_back(instance);
		}

		offset += ahs_length;
	}

	return offset == ahs_in.second;
}

bool iscsi_pdu_bhs::set_data(const std::pair<const uint8_t *, size_t> & data_in)
{
	if (data_in.second == 0 || data_in.second > 16777215)
		return false;

	delete [] data.first;
	data.second = data_in.second;
	data.first  = duplicate_new(data_in.first, data_in.second);

	return true;
}

std::optional<std::pair<const uint8_t *, size_t> > iscsi_pdu_bhs::get_data() const
{
	if (data.second == 0)
		return std::nullopt;

	return { { data.first, data.second } };
}

std::vector<blob_t> iscsi_pdu_bhs::get() const
{
	return get_helper(bhs, nullptr, 0);
}

std::optional<iscsi_response_set> iscsi_pdu_bhs::get_response(scsi *const sd)
{
	DOLOG(logging::ll_debug, "iscsi_pdu_bhs::get_response", ses->get_endpoint_name(), "invoked!");
	assert(0);
	return std::nullopt;
}

blob_t iscsi_pdu_bhs::get_raw() const
{
	size_t copy_len    = sizeof pdu_bytes;
	assert(copy_len == 48);
	uint8_t *copy_data = duplicate_new(pdu_bytes, copy_len);

	return { copy_data, copy_len };
}

/*--------------------------------------------------------------------------*/
// AHS

iscsi_pdu_ahs::iscsi_pdu_ahs()
{
	assert(sizeof(__ahs_header__) == 3);
}

iscsi_pdu_ahs::~iscsi_pdu_ahs()
{
	delete [] ahs_back;
}

bool iscsi_pdu_ahs::set(const uint8_t *const in, const size_t n)
{
	if (n < 3)
		return false;

	size_t expected_size = my_NTOHS(reinterpret_cast<const __ahs_header__ *>(in)->length);
	if (expected_size + 3 != n)
		return false;

	ahs_back = new uint8_t[expected_size + 3]();
	memcpy(ahs_back, in, n);
	ahs = reinterpret_cast<__ahs_header__ *>(ahs_back);

	return true;
}

blob_t iscsi_pdu_ahs::get()
{
	uint16_t expected_size = my_NTOHS(reinterpret_cast<const __ahs_header__ *>(ahs)->length);
	uint32_t out_size      = sizeof(__ahs_header__) + expected_size;
	uint8_t *out           = duplicate_new(ahs, out_size);

	return { out, out_size };
}

/*--------------------------------------------------------------------------*/

iscsi_pdu_login_request::iscsi_pdu_login_request(session *const ses, const std::optional<std::pair<std::string, std::string> > with_chap_in): iscsi_pdu_bhs(ses), with_chap(with_chap_in)
{
	assert(sizeof(*login_req) == 48);

	*login_req = { };
}

bool has_key(const std::string & value, const std::string & key)
{
	auto parts = split(value, ",");
	for(const auto & part: parts) {
		if (part == key)
			return true;
	}

	return false;
}

bool has_CRC32C(const std::string & value)
{
	return has_key(value, "CRC32C");
}

bool has_CHAP(const std::string & value)
{
	return has_key(value, "CHAP");
}

bool iscsi_pdu_login_request::set_data(const std::pair<const uint8_t *, size_t> & data_in)
{
	if (iscsi_pdu_bhs::set_data(data_in) == false) {
		DOLOG(logging::ll_warning, "iscsi_pdu_login_request::set_data", ses->get_endpoint_name(), "iscsi_pdu_bhs::set_data returned false");
		return false;
	}

	auto        session_type = ses->get_session_type();
	auto        kvs_in       = data_to_text_array(data.first, data.second);
	uint32_t    max_burst    = ~0;
	uint32_t    max_seg_len  = ses->get_max_seg_len();
	for(const auto & kv: kvs_in) {
		DOLOG(logging::ll_debug, "iscsi_pdu_login_request::set_data", ses->get_endpoint_name(), "kv %s", kv.c_str());

		auto parts = split(kv, "=");
		if (parts.size() < 2)
			continue;

		if (parts[1] == "Irrelevant")
			continue;

		try {
			if (parts[0] == "MaxBurstLength")
				max_burst = std::min(max_burst, uint32_t(std::stoi(parts[1])));
			else if (parts[0] == "FirstBurstLength")
				max_burst = std::min(max_burst, uint32_t(std::stoi(parts[1])));
			else if (parts[0] == "MaxRecvDataSegmentLength")
				max_seg_len = std::min(max_seg_len, uint32_t(std::stoi(parts[1])));
			else if (parts[0] == "InitiatorName")
				initiator = parts[1];
			else if (parts[0] == "HeaderDigest")
				ses->set_header_digest(has_CRC32C(parts[1]));
			else if (parts[0] == "DataDigest")
				ses->set_data_digest(has_CRC32C(parts[1]));
			else if (parts[0] == "CHAP_N") {
				if (ses->set_chap_N(parts[1]) == false) {
					DOLOG(logging::ll_warning, "iscsi_pdu_login_request::set_data", ses->get_endpoint_name(),
							"CHAP_N was already set");
				}
			}
			else if (parts[0] == "CHAP_R") {
				if (ses->set_chap_R(parts[1]) == false) {
					DOLOG(logging::ll_warning, "iscsi_pdu_login_request::set_data", ses->get_endpoint_name(),
							"CHAP_R was already set");
				}
			}
			else if (parts[0] == "SessionType") {
				bool ok = false;

				if (parts[1] == "Discovery")
					ok = ses->set_session_type(discovery);
				else if (parts[1] == "Normal")
					ok = ses->set_session_type(normal);

				if (!ok) {
					DOLOG(logging::ll_warning, "iscsi_pdu_login_request::set_data", ses->get_endpoint_name(),
							"Error during SessionType \"%s\"", parts[1].c_str());
					return false;
				}
			}
			else if (parts[0] == "AuthMethod") {
				if (ses->get_chap_state() == none) {
					bool has_chap { has_CHAP(parts[1]) };
					if (with_chap.has_value() && has_chap == false) {
						DOLOG(logging::ll_warning, "iscsi_pdu_login_request::set_data", ses->get_endpoint_name(), "No AuthMethod with CHAP");
						return false;
					}
					ses->set_chap_state(select_auth_type);
				}
			}
		}
		catch (std::invalid_argument const & ex) {
			DOLOG(logging::ll_warning, "iscsi_pdu_login_request::set_data", ses->get_endpoint_name(), "value \"%s\" for \"%s\" is invalid", parts[1].c_str(), parts[0].c_str());
		}
		catch (std::out_of_range const& ex) {
			DOLOG(logging::ll_warning, "iscsi_pdu_login_request::set_data", ses->get_endpoint_name(), "value \"%s\" for \"%s\" is out of range", parts[1].c_str(), parts[0].c_str());
		}
	}

	if (max_seg_len == 0 || max_burst == 0) {
		DOLOG(logging::ll_warning, "iscsi_pdu_login_request::set_data", ses->get_endpoint_name(), "MaxRecvDataSegmentLength (%d) and FirstBurstLength/MaxBurstLength (%d) must be > 0", max_seg_len, max_burst);
		return false;
	}

	ses->set_max_seg_len(max_seg_len);

	if (max_burst < uint32_t(~0)) {
		DOLOG(logging::ll_debug, "iscsi_pdu_login_request::set_data", ses->get_endpoint_name(), "set max-burst to %u", max_burst);
		ses->set_ack_interval(max_burst);
	}

	return true;
}

std::vector<blob_t> iscsi_pdu_login_request::get() const
{
	return get_helper(login_req, nullptr, 0, false);
}

std::optional<iscsi_response_set> iscsi_pdu_login_request::get_response(scsi *const sd)
{
	iscsi_response_set response;
	auto reply_pdu = new iscsi_pdu_login_reply(ses, with_chap);
	if (reply_pdu->set(*this) == false) {
		delete reply_pdu;
		return std::nullopt;
	}
	response.responses.push_back(reply_pdu);

	return response;
}

/*--------------------------------------------------------------------------*/

iscsi_pdu_login_reply::iscsi_pdu_login_reply(session *const ses, const std::optional<std::pair<std::string, std::string> > with_chap_in): iscsi_pdu_bhs(ses), with_chap(with_chap_in)
{
	assert(sizeof(*login_reply) == 48);
}

iscsi_pdu_login_reply::~iscsi_pdu_login_reply()
{
	delete [] login_reply_reply_data.first;
}

bool iscsi_pdu_login_reply::set(const iscsi_pdu_login_request & reply_to)
{
	enum { not_set, continue_chap_handshake, emit_discovery_response, emit_normal_response } handshake_phase = not_set;
	int  CSG = reply_to.get_CSG();
	int  NSG = reply_to.get_NSG();
	bool T   = NSG != CSG;

	if (ses->get_session_type() == discovery) {
		DOLOG(logging::ll_debug, "iscsi_pdu_login_reply::set", ses->get_endpoint_name(), "discovery mode");
		if (with_chap.has_value()) {
			DOLOG(logging::ll_debug, "iscsi_pdu_login_reply::set", ses->get_endpoint_name(), "with chap");
			if (ses->get_chap_state() == auth_failed) {
				T = false;
				return false;
			}
			if (ses->get_chap_state() == auth_success) {
				handshake_phase = emit_discovery_response;
			}
			else {
				handshake_phase = continue_chap_handshake;
				T = false;
				if (ses->get_chap_state() == none)
					ses->set_chap_state(select_auth_type);
			}
		}
		else {
			DOLOG(logging::ll_debug, "iscsi_pdu_login_reply::set", ses->get_endpoint_name(), "no chap");
			handshake_phase = emit_discovery_response;
			ses->set_chap_state(auth_success);
		}
	}
	else if (ses->get_session_type() == normal) {
		DOLOG(logging::ll_debug, "iscsi_pdu_login_reply::set", ses->get_endpoint_name(), "normal mode");
		if (with_chap.has_value()) {
			DOLOG(logging::ll_debug, "iscsi_pdu_login_reply::set", ses->get_endpoint_name(), "with chap");
			if (ses->get_chap_state() == auth_failed) {
				T = false;
				return false;
			}
			if (ses->get_chap_state() == auth_success) {
				handshake_phase = emit_normal_response;
			}
			else {
				handshake_phase = continue_chap_handshake;
				T = false;
			}
		}
		else {
			DOLOG(logging::ll_debug, "iscsi_pdu_login_reply::set", ses->get_endpoint_name(), "no chap");
			handshake_phase = emit_normal_response;
			ses->set_chap_state(auth_success);
		}
	}
	else {
		DOLOG(logging::ll_debug, "iscsi_pdu_login_reply::set", ses->get_endpoint_name(), "Invalid mode");
		T = false;
		return false;
	}

	assert(handshake_phase != not_set);
	assert(NSG == 0 || NSG == 1 || NSG == 3);

	DOLOG(logging::ll_debug, "iscsi_pdu_login_reply::set", ses->get_endpoint_name(), "%s mode, CSG %d (%s), NSG %d (%s) -> %s",
			ses->get_session_type() == discovery ? "discovery":"normal",
			reply_to.get_CSG(), csg_nsg_to_text[reply_to.get_CSG()], reply_to.get_NSG(), csg_nsg_to_text[reply_to.get_NSG()],
			T ? "true" : "false");

	if (handshake_phase == emit_discovery_response) {
		DOLOG(logging::ll_debug, "iscsi_pdu_login_reply::set", ses->get_endpoint_name(), "emit discovery response");

		std::pair<uint8_t *, size_t> temp {};

		if (CSG == 1 && T == false) {
			std::vector<std::string> kvs {
				"TargetPortalGroupTag=1",
				"DefaultTime2Wait=2",
				"DefaultTime2Retain=20",
				"InitialR2T=Yes",
				"DataPDUInOrder=No",
				myformat("FirstBurstLength=%d", MAX_DATA_SEGMENT_SIZE),
				myformat("MaxBurstLength=%d", MAX_DATA_SEGMENT_SIZE),
				myformat("MaxRecvDataSegmentLength=%d", MAX_DATA_SEGMENT_SIZE),
			};
			temp = text_array_to_data(kvs);
		}
		else {
			std::vector<std::string> kvs {
				"TargetPortalGroupTag=1",
			};
			temp = text_array_to_data(kvs);
		}

		login_reply_reply_data.first  = temp.first;
		login_reply_reply_data.second = temp.second;
	}
	else if (handshake_phase == continue_chap_handshake) {
		auto chap_state = ses->get_chap_state();

		DOLOG(logging::ll_debug, "iscsi_pdu_login_reply::set", ses->get_endpoint_name(), "(continue) CHAP handshake (chap state: %d)", chap_state);
		assert(with_chap.has_value());

		std::vector<std::string> kvs;
		if (chap_state == select_auth_type) {
			DOLOG(logging::ll_debug, "iscsi_pdu_login_reply::set", ses->get_endpoint_name(), "return CHAP request");
			kvs.push_back("AuthMethod=CHAP");
			ses->set_chap_state(reply_with_chap_r);
		}
		else if (chap_state == reply_with_chap_r) {
			kvs.push_back("CHAP_A=5");  // MD5
			kvs.push_back(myformat("CHAP_I=%d", ses->get_chap_I()));
			kvs.push_back("CHAP_C=" + ses->get_chap_C());
			ses->set_chap_state(verify_password);
		}
		else if (chap_state == auth_failed)
			return false;
		else if (chap_state == verify_password) {
			if (ses->get_chap_N() != with_chap.value().first) {
				ses->set_chap_state(auth_failed);
				DOLOG(logging::ll_warning, "iscsi_pdu_login_request::set_data", ses->get_endpoint_name(), "username mismatch");
				return false;
			}

			std::string CHAP_R { ses->get_chap_R() };
			if (CHAP_R.size() != 34 || CHAP_R.substr(0, 2) != "0x") {
				ses->set_chap_state(auth_failed);
				DOLOG(logging::ll_warning, "iscsi_pdu_login_request::set_data", ses->get_endpoint_name(), "CHAP_R is garbage");
				return false;
			}

			auto hextoval { [](int c) { return c > '9' ? c - 'a' + 10: (c - '0'); } };

			uint8_t *input = from_hex(CHAP_R.substr(2));

			std::string CHAP_C { ses->get_chap_C().substr(2) };
			size_t   chap_c_len { CHAP_C.size() / 2 };
			uint8_t *chap_c_bin { from_hex(ses->get_chap_C().substr(2)) };

			size_t compare_input_length = 1 + with_chap.value().second.size() + chap_c_len;
			uint8_t *compare_input = new uint8_t[compare_input_length]();
			compare_input[0] = ses->get_chap_I();
			memcpy(&compare_input[1], with_chap.value().second.c_str(), with_chap.value().second.size());
			memcpy(&compare_input[1 + with_chap.value().second.size()], chap_c_bin, chap_c_len);
			uint8_t md5_digest_to_compare[16] { 0xff };  // initialized with 0xff so not to be equal to input in any case
			calc_md5(compare_input, compare_input_length, md5_digest_to_compare);
			bool compare_result { memcmp(input, md5_digest_to_compare, 16) == 0 };
			delete [] compare_input;
			delete [] chap_c_bin;
			delete [] input;

			if (compare_result == true) {  // if CHAP_R is correct
				ses->set_chap_state(auth_success);
				DOLOG(logging::ll_debug, "iscsi_pdu_login_request::set_data", ses->get_endpoint_name(), "authentication succeeded");
			}
			else {
				DOLOG(logging::ll_debug, "iscsi_pdu_login_request::set_data", ses->get_endpoint_name(), "authentication failed");
				ses->set_chap_state(auth_failed);
				return false;
			}
		}
		else {
			DOLOG(logging::ll_error, "iscsi_pdu_login_reply::set", ses->get_endpoint_name(), "Unexpected state %d", chap_state);
			return false;
		}

		for(const auto & kv : kvs)
			DOLOG(logging::ll_debug, "iscsi_pdu_login_reply::set", ses->get_endpoint_name(), "send KV \"%s\"", kv.c_str());
		auto temp = text_array_to_data(kvs);
		login_reply_reply_data.first  = temp.first;
		login_reply_reply_data.second = temp.second;
	}
	else if (handshake_phase == emit_normal_response) {
		std::pair<uint8_t *, size_t> temp {};

		if (CSG == 1 && T == false) {
			std::vector<std::string> kvs {
				ses->get_header_digest() ? "HeaderDigest=CRC32C" : "HeaderDigest=None",
				ses->get_data_digest  () ? "DataDigest=CRC32C"   : "DataDigest=None",
				"DefaultTime2Wait=2",
				"DefaultTime2Retain=20",
				"InitialR2T=Yes",
				"DataPDUInOrder=No",
				myformat("FirstBurstLength=%d", MAX_DATA_SEGMENT_SIZE),
				myformat("MaxBurstLength=%d", MAX_DATA_SEGMENT_SIZE),
				myformat("MaxRecvDataSegmentLength=%d", MAX_DATA_SEGMENT_SIZE),
			};
			if (with_chap.has_value())
				kvs.push_back("AuthMethod=CHAP");
			else
				kvs.push_back("AuthMethod=None");
			temp = text_array_to_data(kvs);
		}
		else {
			std::vector<std::string> kvs { };
			temp = text_array_to_data(kvs);
		}
		login_reply_reply_data.first  = temp.first;
		login_reply_reply_data.second = temp.second;
	}

	*login_reply = { };
	set_bits(&login_reply->b1, 7, 1, false);  // filler 1
	set_bits(&login_reply->b1, 6, 1, false);  // filler 0
	set_bits(&login_reply->b1, 0, 6, o_login_resp);  // opcode

	set_bits(&login_reply->b2, 7, 1, T);  // T
	set_bits(&login_reply->b2, 6, 1, false);  // C
	set_bits(&login_reply->b2, 2, 2, CSG);
	set_bits(&login_reply->b2, 0, 2, NSG);

	login_reply->versionmax = reply_to.get_versionmin();
	login_reply->versionact = reply_to.get_versionmin();
	login_reply->datalenH   = login_reply_reply_data.second >> 16;
	login_reply->datalenM   = login_reply_reply_data.second >>  8;
	login_reply->datalenL   = login_reply_reply_data.second      ;
	memcpy(login_reply->ISID, reply_to.get_ISID(), 6);
	if (NSG == 3) {
		while(login_reply->TSIH == 0) {
			if (my_getrandom(&login_reply->TSIH, sizeof login_reply->TSIH) == false) {
				DOLOG(logging::ll_error, "iscsi_pdu_login_reply::set", ses->get_endpoint_name(), "random generator returned an error");
				return false;
			}
		}
	}
	login_reply->Itasktag   = reply_to.get_Itasktag();
	login_reply->StatSN     = my_HTONL(CSG == 0 ? 0 : 1);
	auto cmd_sn = reply_to.get_CmdSN();
	ses->init_cmd_sn(cmd_sn);
	login_reply->ExpCmdSN   = my_HTONL(cmd_sn);
	login_reply->MaxCmdSN   = my_HTONL(cmd_sn + (NSG < 3 ? 1 : MAX_MSG_DEPTH));

	return true;
}

std::vector<blob_t> iscsi_pdu_login_reply::get() const
{
	return get_helper(login_reply, login_reply_reply_data.first, login_reply_reply_data.second, false);
}

/*--------------------------------------------------------------------------*/

iscsi_pdu_scsi_cmd::iscsi_pdu_scsi_cmd(session *const ses): iscsi_pdu_bhs(ses)
{
	assert(sizeof(*cdb_pdu_req) == 48);
	assert(offsetof(__cdb_pdu_req__, Itasktag ) == 16);
	assert(offsetof(__cdb_pdu_req__, expdatlen) == 20);
	assert(offsetof(__cdb_pdu_req__, CmdSN    ) == 24);
}

bool iscsi_pdu_scsi_cmd::set(const uint8_t *const in, const size_t n)
{
	if (iscsi_pdu_bhs::set(in, n) == false) {
		DOLOG(logging::ll_info, "iscsi_pdu_scsi_cmd::set", ses->get_endpoint_name(), "iscsi_pdu_bhs::set returned error state");
		return false;
	}

	// TODO further validation

	return true;
}

std::vector<blob_t> iscsi_pdu_scsi_cmd::get() const
{
	return get_helper(cdb_pdu_req, nullptr, 0);
}

std::optional<iscsi_response_set> iscsi_pdu_scsi_cmd::get_response(scsi *const sd, const uint8_t status)
{
	// TODO: handle errors (see 'status')
	iscsi_response_set response;

	auto *pdu_scsi_response = new iscsi_pdu_scsi_response(ses) /* 0x21 */;
	if (pdu_scsi_response->set(*this, { }, { }, { }) == false) {
		DOLOG(logging::ll_info, "iscsi_pdu_scsi_cmd::get_response", ses->get_endpoint_name(), "iscsi_pdu_scsi_response::set returned error");
		delete pdu_scsi_response;
		return std::nullopt;
	}

	response.responses.push_back(pdu_scsi_response);

	return response;
}

std::optional<iscsi_response_set> iscsi_pdu_scsi_cmd::get_response(scsi *const sd)
{
	const uint64_t lun = get_LUN_nr();	
	DOLOG(logging::ll_debug, "iscsi_pdu_scsi_cmd::get_response", ses->get_endpoint_name(), "working on ITT %08x for LUN %" PRIu64, get_Itasktag(), lun);

	uint64_t iscsi_expected = get_ExpDatLen();
	auto     scsi_reply     = sd->send(ses->get_io_stats(), lun, get_CDB(), 16, data);
	if (scsi_reply.has_value() == false) {
		DOLOG(logging::ll_warning, "iscsi_pdu_scsi_cmd::get_response", ses->get_endpoint_name(), "scsi::send returned nothing");
		return std::nullopt;
	}

	iscsi_response_set response;
	bool               ok       = true;

	if (scsi_reply.value().io.is_inline) {
		auto pdu_data_in = new iscsi_pdu_scsi_data_in(ses);  // 0x25
		DOLOG(logging::ll_debug, "iscsi_pdu_scsi_cmd::get_response", ses->get_endpoint_name(), "sending SCSI DATA-IN with %zu payload bytes, is meta: %d", scsi_reply.value().io.what.data.second, scsi_reply.value().data_is_meta);

		if (pdu_data_in->set(*this, scsi_reply.value().io.what.data, scsi_reply.value().data_is_meta) == false) {
			ok = false;
			DOLOG(logging::ll_error, "iscsi_pdu_scsi_cmd::get_response", ses->get_endpoint_name(), "iscsi_pdu_scsi_data_in::set returned error state");
		}
		response.responses.push_back(pdu_data_in);
		delete [] scsi_reply.value().io.what.data.first;
	}
	else {
		assert(scsi_reply.value().io.what.data.first == nullptr);
	}

	iscsi_pdu_bhs *pdu_scsi_response = nullptr;
	if (scsi_reply.value().type == ir_as_is || scsi_reply.value().type == ir_empty_sense) {
		if (scsi_reply.value().sense_data.empty() == false || scsi_reply.value().type == ir_empty_sense) {
			auto *temp = new iscsi_pdu_scsi_response(ses) /* 0x21 */;
			DOLOG(logging::ll_debug, "iscsi_pdu_scsi_cmd::get_response", ses->get_endpoint_name(), "sending SCSI response with %zu sense bytes", scsi_reply.value().sense_data.size());

			std::optional<uint8_t> iscsi_status;
			auto & sense_data = scsi_reply.value().sense_data;
			if (sense_data == sd->error_reservation_conflict())
				iscsi_status = 0x18;  // RESERVATION CONFLICT

			if (temp->set(*this, sense_data, { }, iscsi_status) == false) {
				ok = false;
				DOLOG(logging::ll_info, "iscsi_pdu_scsi_cmd::get_response", ses->get_endpoint_name(), "iscsi_pdu_scsi_response::set returned error");
			}

			pdu_scsi_response = temp;
		}
	}
	else if (scsi_reply.value().type == ir_r2t) {
		assert(scsi_reply.value().amount_of_data_expected.has_value());
		uint64_t scsi_expected               = scsi_reply.value().amount_of_data_expected.value();
		bool     r2t_would_under_or_overflow = scsi_expected != iscsi_expected;

		if (r2t_would_under_or_overflow) {
			auto *temp = new iscsi_pdu_scsi_response(ses) /* 0x21 */;

			std::pair<residual, uint32_t> residual_state { };

			if (scsi_expected < iscsi_expected)
				residual_state = { iSR_UNDERFLOW, iscsi_expected - scsi_expected };
			else if (scsi_expected > iscsi_expected)
				residual_state = { iSR_OVERFLOW, scsi_expected - iscsi_expected };
			else
				assert(0);

			if (temp->set(*this, { }, residual_state, { }) == false) {
				ok = false;
				DOLOG(logging::ll_info, "iscsi_pdu_scsi_cmd::get_response", ses->get_endpoint_name(), "iscsi_pdu_scsi_response::set returned error");
			}

			pdu_scsi_response = temp;
		}
		else {
			auto *temp = new iscsi_pdu_scsi_r2t(ses) /* 0x31 */;
			DOLOG(logging::ll_debug, "iscsi_pdu_scsi_cmd::get_response", ses->get_endpoint_name(), "sending R2T with %zu sense bytes", scsi_reply.value().sense_data.size());

			uint32_t TTT = 0;
			uint32_t ITT = get_Itasktag();
			if (ITT != 0xffffffff) {
				DOLOG(logging::ll_debug, "iscsi_pdu_scsi_cmd::get_response", ses->get_endpoint_name(), "has an ITT: %08x", ITT);
				TTT = ITT;
			}
			else if (my_getrandom(&TTT) == false) {
				DOLOG(logging::ll_debug, "iscsi_pdu_scsi_cmd::get_response", ses->get_endpoint_name(), "my_getrandom failed");
				ok = false;
			}
			else {
				DOLOG(logging::ll_debug, "iscsi_pdu_scsi_cmd::get_response", ses->get_endpoint_name(), "TTT is %08x", TTT);
			}

			if (ses->init_r2t_session(scsi_reply.value().r2t, scsi_reply.value().r2t.fua, this, TTT) == false) {
				DOLOG(logging::ll_debug, "iscsi_pdu_scsi_cmd::get_response", ses->get_endpoint_name(), "cannot add R2T session");
				ok = false;
			}

			if (ok && temp->set(*this, TTT, scsi_reply.value().r2t.bytes_done, scsi_reply.value().r2t.bytes_left) == false) {
				ok = false;
				DOLOG(logging::ll_info, "iscsi_pdu_scsi_cmd::get_response", ses->get_endpoint_name(), "iscsi_pdu_scsi_response::set returned error");
			}

			pdu_scsi_response = temp;
		}
	}

	if (pdu_scsi_response)
		response.responses.push_back(pdu_scsi_response);

	if (!ok) {
		for(auto & r: response.responses)
			delete r;

		DOLOG(logging::ll_info, "iscsi_pdu_scsi_cmd::get_response", ses->get_endpoint_name(), "failed");

		return std::nullopt;
	}

	if (scsi_reply.value().io.is_inline == false && scsi_reply.value().io.what.location.n_sectors > 0) {
		DOLOG(logging::ll_debug, "iscsi_pdu_scsi_cmd::get_response", ses->get_endpoint_name(), "queing stream");

		response.to_stream = scsi_reply.value().io.what.location;
	}

	return response;
}

/*--------------------------------------------------------------------------*/

iscsi_pdu_scsi_response::iscsi_pdu_scsi_response(session *const ses): iscsi_pdu_bhs(ses)
{
	assert(sizeof(*pdu_response) == 48);
}

iscsi_pdu_scsi_response::~iscsi_pdu_scsi_response()
{
	delete [] pdu_response_data.first;
}

bool iscsi_pdu_scsi_response::set(const iscsi_pdu_scsi_cmd & reply_to, const std::vector<uint8_t> & scsi_sense_data, std::optional<std::pair<residual, uint32_t> > has_residual, const std::optional<uint8_t> iscsi_status)
{
	size_t sense_data_size              = scsi_sense_data.size();
	size_t reply_data_plus_sense_header = sense_data_size > 0 ? 2 + sense_data_size : 0;

	*pdu_response = { };
	set_bits(&pdu_response->b1, 0, 6, o_scsi_resp);  // 0x21
	set_bits(&pdu_response->b1, 6, 1, false);
	set_bits(&pdu_response->b1, 7, 1, false);

	set_bits(&pdu_response->b2, 7, 1, true);

	pdu_response->datalenH   = reply_data_plus_sense_header >> 16;
	pdu_response->datalenM   = reply_data_plus_sense_header >>  8;
	pdu_response->datalenL   = reply_data_plus_sense_header      ;
	pdu_response->Itasktag   = reply_to.get_Itasktag();
	pdu_response->StatSN     = my_HTONL(reply_to.get_ExpStatSN());

	auto new_cmd_sn = ses->get_exp_cmd_sn();
	pdu_response->ExpCmdSN   = my_HTONL(new_cmd_sn);
	pdu_response->MaxCmdSN   = my_HTONL(new_cmd_sn + MAX_MSG_DEPTH - 1);

	pdu_response->ExpDataSN  = my_HTONL(0);

	if (has_residual.has_value()) {
		if (has_residual.value().first == iSR_UNDERFLOW)
			set_bits(&pdu_response->b2, 1, 1, true);  // U (residual underflow)
		else if (has_residual.value().first == iSR_OVERFLOW)
			set_bits(&pdu_response->b2, 2, 1, true);  // O (residual overflow)
		else
			return false;

		pdu_response->ResidualCt = my_HTONL(has_residual.value().second);
	}

	pdu_response_data.second = reply_data_plus_sense_header;
	if (pdu_response_data.second) {
		DOLOG(logging::ll_info, "iscsi_pdu_scsi_response::set", ses->get_endpoint_name(), "CHECK CONDITION");

		if (iscsi_status.has_value()) {
			pdu_response->status   = iscsi_status.value();
			pdu_response->response = 0x01;  // target failure
		}
		else {
			pdu_response->status   = 0x02;  // check condition
			pdu_response->response = 0x00;  // command completed at target(!)
		}
		pdu_response->ExpDataSN = 0;

		pdu_response_data.first    = new uint8_t[pdu_response_data.second]();
		pdu_response_data.first[0] = sense_data_size >> 8;
		pdu_response_data.first[1] = sense_data_size;
		memcpy(pdu_response_data.first + 2, scsi_sense_data.data(), sense_data_size);
	}

	return true;
}

std::vector<blob_t> iscsi_pdu_scsi_response::get() const
{
	return get_helper(pdu_response, pdu_response_data.first, pdu_response_data.second);
}

/*--------------------------------------------------------------------------*/

iscsi_pdu_scsi_data_in::iscsi_pdu_scsi_data_in(session *const ses): iscsi_pdu_bhs(ses)
{
	assert(sizeof(*pdu_data_in) == 48);
}

iscsi_pdu_scsi_data_in::~iscsi_pdu_scsi_data_in()
{
	delete [] pdu_data_in_data.first;
	delete reply_to_copy;
}

bool iscsi_pdu_scsi_data_in::set(const iscsi_pdu_scsi_cmd & reply_to, const std::pair<uint8_t *, size_t> scsi_reply_data, const bool has_sense)
{
	DOLOG(logging::ll_debug, "iscsi_pdu_scsi_data_in::set", ses->get_endpoint_name(), "%zu payload bytes, has_sense: %d", scsi_reply_data.second, has_sense);

	auto temp = reply_to.get_raw();
	reply_to_copy = new iscsi_pdu_scsi_cmd(ses);
	reply_to_copy->set(temp.data, temp.n);
	delete [] temp.data;

	pdu_data_in_data.second = scsi_reply_data.second;
	if (pdu_data_in_data.second)
		pdu_data_in_data.first = duplicate_new(scsi_reply_data.first, pdu_data_in_data.second);

	return true;
}

std::vector<blob_t> iscsi_pdu_scsi_data_in::get() const
{
	std::vector<blob_t> v_out;

	// resize to limit
	auto use_pdu_data_size = pdu_data_in_data.second;

	size_t expdatlen = size_t(reply_to_copy->get_ExpDatLen());
	if (use_pdu_data_size > expdatlen)
		DOLOG(logging::ll_warning, "iscsi_pdu_scsi_data_in", ses->get_endpoint_name(), "requested less (%zu) than wat is available (%zu)", expdatlen, use_pdu_data_size);
	else if (use_pdu_data_size == 0)
		DOLOG(logging::ll_warning, "iscsi_pdu_scsi_data_in", ses->get_endpoint_name(), "trying to send DATA-IN without data");

	use_pdu_data_size = std::min(use_pdu_data_size, expdatlen);

	auto   block_size = ses->get_block_size();
	size_t n_to_do    = (use_pdu_data_size + block_size - 1) / block_size;

	for(size_t i=0, count=0; i<use_pdu_data_size; i += block_size, count++) {  // 4kB blocks
		*pdu_data_in = { };
		set_bits(&pdu_data_in->b1, 0, 6, o_scsi_data_in);  // 0x25
		bool last_block = count == n_to_do - 1;
		if (last_block) {
			set_bits(&pdu_data_in->b2, 7, 1, true);  // F
			if (pdu_data_in_data.second < reply_to_copy->get_ExpDatLen()) {
				set_bits(&pdu_data_in->b2, 1, 1, true);  // U
				pdu_data_in->ResidualCt = my_HTONL(reply_to_copy->get_ExpDatLen() - pdu_data_in_data.second);
			}
			else if (pdu_data_in_data.second > reply_to_copy->get_ExpDatLen()) {
				set_bits(&pdu_data_in->b2, 2, 1, true);  // O
				pdu_data_in->ResidualCt = my_HTONL(pdu_data_in_data.second - reply_to_copy->get_ExpDatLen());
			}
			set_bits(&pdu_data_in->b2, 0, 1, true);  // S
		}
		size_t cur_len = std::min(use_pdu_data_size - i, size_t(block_size));
		DOLOG(logging::ll_debug, "iscsi_pdu_scsi_data_in::get", ses->get_endpoint_name(), "block %zu, last_block: %d, cur_len: %zu", count, last_block, cur_len);
		pdu_data_in->datalenH   = cur_len >> 16;
		pdu_data_in->datalenM   = cur_len >>  8;
		pdu_data_in->datalenL   = cur_len      ;
		memcpy(pdu_data_in->LUN, reply_to_copy->get_LUN(), sizeof pdu_data_in->LUN);
		pdu_data_in->Itasktag   = reply_to_copy->get_Itasktag();
		pdu_data_in->StatSN     = my_HTONL(reply_to_copy->get_ExpStatSN());
		pdu_data_in->ExpCmdSN   = my_HTONL(ses->get_exp_cmd_sn());
		pdu_data_in->MaxCmdSN   = my_HTONL(ses->get_exp_cmd_sn() + MAX_MSG_DEPTH - 1);
		pdu_data_in->DataSN     = my_HTONL(ses->get_inc_datasn(reply_to_copy->get_Itasktag()));
		pdu_data_in->bufferoff  = my_HTONL(i);

		auto temp_out = get_helper(pdu_data_in, pdu_data_in_data.first + i, cur_len);
		v_out.push_back(temp_out.at(0));
	}

	DOLOG(logging::ll_debug, "iscsi_pdu_scsi_data_in::get", ses->get_endpoint_name(), "returning %zu PDUs", v_out.size());

	return v_out;
}

std::pair<blob_t, uint8_t *> iscsi_pdu_scsi_data_in::gen_data_in_pdu(session *const ses, const iscsi_pdu_scsi_cmd & reply_to, const std::optional<std::pair<residual, uint32_t> > & has_residual, const uint32_t offset_in_data, const uint32_t data_is_n_bytes, const bool is_last_block)
{
	__pdu_data_in__ pdu_data_in { };

	set_bits(&pdu_data_in.b1, 0, 6, o_scsi_data_in);  // 0x25
	if (is_last_block) {
		set_bits(&pdu_data_in.b2, 7, 1, true);  // F

		set_bits(&pdu_data_in.b2, 0, 1, true);  // S
	}
	pdu_data_in.datalenH   = data_is_n_bytes >> 16;
	pdu_data_in.datalenM   = data_is_n_bytes >>  8;
	pdu_data_in.datalenL   = data_is_n_bytes      ;
	memcpy(pdu_data_in.LUN, reply_to.get_LUN(), sizeof pdu_data_in.LUN);
	pdu_data_in.Itasktag   = reply_to.get_Itasktag();
	pdu_data_in.StatSN     = my_HTONL(reply_to.get_ExpStatSN());
	pdu_data_in.ExpCmdSN   = my_HTONL(reply_to.get_CmdSN() + 1);
	pdu_data_in.MaxCmdSN   = my_HTONL(reply_to.get_CmdSN() + MAX_MSG_DEPTH);
	pdu_data_in.DataSN     = my_HTONL(ses->get_inc_datasn(reply_to.get_Itasktag()));
	pdu_data_in.bufferoff  = my_HTONL(offset_in_data);

	if (has_residual.has_value()) {
		pdu_data_in.ResidualCt = my_HTONL(has_residual.value().second);

		if (has_residual.value().first == iSR_UNDERFLOW)
			set_bits(&pdu_data_in.b2, 1, 1, true);  // U
		else if (has_residual.value().first == iSR_OVERFLOW)
			set_bits(&pdu_data_in.b2, 2, 1, true);  // O
		else
			assert(0);
	}

	size_t out_size = sizeof(pdu_data_in) + data_is_n_bytes;
	out_size = (out_size + 3) & ~3;

	if (ses->get_header_digest())
		out_size += sizeof(uint32_t);
	if (ses->get_data_digest())
		out_size += sizeof(uint32_t);

	uint8_t *out      = new (std::nothrow) uint8_t[out_size]();
	uint8_t *out_data = nullptr;
	if (out) {
		const size_t pdu_size = sizeof pdu_data_in;
		memcpy(out, &pdu_data_in, pdu_size);  // data is set by caller! (to reduce memcpy's)

		if (ses->get_header_digest()) {
			uint32_t crc32 = crc32_0x11EDC6F41(reinterpret_cast<const uint8_t *>(&pdu_data_in), pdu_size, { }).first;
			memcpy(&out[pdu_size], &crc32, sizeof crc32);
			out_data = &out[pdu_size + sizeof crc32];
		}
		else {
			out_data = &out[pdu_size];
		}
	}
	else {
		out_size = 0;
	}

	return { { out, out_size }, out_data };
}

/*--------------------------------------------------------------------------*/

iscsi_pdu_scsi_data_out::iscsi_pdu_scsi_data_out(session *const ses): iscsi_pdu_bhs(ses)
{
	assert(sizeof(*pdu_data_out) == 48);
}

iscsi_pdu_scsi_data_out::~iscsi_pdu_scsi_data_out()
{
	delete [] pdu_data_out_data.first;
}

bool iscsi_pdu_scsi_data_out::set(const iscsi_pdu_scsi_cmd & reply_to, const std::pair<uint8_t *, size_t> scsi_reply_data)
{
	DOLOG(logging::ll_debug, "iscsi_pdu_scsi_data_out::set", ses->get_endpoint_name(), "with %zu payload bytes", scsi_reply_data.second);

	pdu_data_out_data.second = scsi_reply_data.second;
	if (pdu_data_out_data.second)
		pdu_data_out_data.first = duplicate_new(scsi_reply_data.first, pdu_data_out_data.second);

	return true;
}

std::vector<blob_t> iscsi_pdu_scsi_data_out::get() const
{
	return { };
}

/*--------------------------------------------------------------------------*/

iscsi_pdu_nop_out::iscsi_pdu_nop_out(session *const ses): iscsi_pdu_bhs(ses)
{
	assert(sizeof(*nop_out) == 48);
}

std::optional<iscsi_response_set> iscsi_pdu_nop_out::get_response(scsi *const sd)
{
	DOLOG(logging::ll_debug, "iscsi_pdu_nop_out::get_response", ses->get_endpoint_name(), "invoked");

	iscsi_response_set response;
	auto reply_pdu = new iscsi_pdu_nop_in(ses);
	if (reply_pdu->set(*this) == false) {
		delete reply_pdu;
		return std::nullopt;
	}
	response.responses.push_back(reply_pdu);

	return response;
}

/*--------------------------------------------------------------------------*/

iscsi_pdu_nop_in::iscsi_pdu_nop_in(session *const ses): iscsi_pdu_bhs(ses)
{
	assert(sizeof(*nop_in) == 48);
}

bool iscsi_pdu_nop_in::set(const iscsi_pdu_nop_out & reply_to)
{
	auto ping_data = reply_to.get_data();

	*nop_in = { };
	set_bits(&nop_in->b1, 0, 6, o_nop_in);  // opcode
	set_bits(&nop_in->b2, 7, 1, true);  // reserved
	if (ping_data.has_value()) {
		nop_in->datalenH = ping_data.value().second >> 16;
		nop_in->datalenM = ping_data.value().second >> 8;
		nop_in->datalenL = ping_data.value().second;
		set_data({ ping_data.value().first, ping_data.value().second });
	}
	memcpy(nop_in->LUN, reply_to.get_LUN(), sizeof nop_in->LUN);
	nop_in->Itasktag   = reply_to.get_Itasktag();
	nop_in->TTT        = reply_to.get_TTT();
	nop_in->StatSN     = my_HTONL(reply_to.get_ExpStatSN());
	nop_in->ExpCmdSN   = my_HTONL(ses->get_exp_cmd_sn());
	nop_in->MaxCmdSN   = my_HTONL(ses->get_exp_cmd_sn() + MAX_MSG_DEPTH - 1);

	return true;
}

std::vector<blob_t> iscsi_pdu_nop_in::get() const
{
	return get_helper(nop_in, data.first, data.second);
}

/*--------------------------------------------------------------------------*/

iscsi_pdu_scsi_r2t::iscsi_pdu_scsi_r2t(session *const ses): iscsi_pdu_bhs(ses)
{
	assert(sizeof(*pdu_scsi_r2t) == 48);
}

iscsi_pdu_scsi_r2t::~iscsi_pdu_scsi_r2t()
{
	delete [] pdu_scsi_r2t_data.first;
}

bool iscsi_pdu_scsi_r2t::set(const iscsi_pdu_scsi_cmd & reply_to, const uint32_t TTT, const uint32_t buffer_offset, const uint32_t data_length)
{
	*pdu_scsi_r2t = { };
	set_bits(&pdu_scsi_r2t->b1, 0, 6, o_r2t);
	set_bits(&pdu_scsi_r2t->b2, 7, 1, true);
	memcpy(pdu_scsi_r2t->LUN, reply_to.get_LUN(), sizeof pdu_scsi_r2t->LUN);
	pdu_scsi_r2t->Itasktag   = reply_to.get_Itasktag();
	pdu_scsi_r2t->TTT        = TTT;
	pdu_scsi_r2t->StatSN     = my_HTONL(reply_to.get_ExpStatSN());
	pdu_scsi_r2t->ExpCmdSN   = my_HTONL(ses->get_exp_cmd_sn());
	pdu_scsi_r2t->MaxCmdSN   = my_HTONL(ses->get_exp_cmd_sn() + MAX_MSG_DEPTH - 1);
	pdu_scsi_r2t->bufferoff  = my_HTONL(buffer_offset);
	pdu_scsi_r2t->DDTF       = my_HTONL(data_length);

	return true;
}

std::vector<blob_t> iscsi_pdu_scsi_r2t::get() const
{
	return get_helper(pdu_scsi_r2t, nullptr, 0);
}

/*--------------------------------------------------------------------------*/

iscsi_pdu_text_request::iscsi_pdu_text_request(session *const ses): iscsi_pdu_bhs(ses)
{
	assert(sizeof(*text_req) == 48);

	*text_req = { };
}

bool iscsi_pdu_text_request::set(const uint8_t *const in, const size_t n)
{
	if (iscsi_pdu_bhs::set(in, n) == false)
		return false;

	if (get_bits(text_req->b2, 0, 6) || text_req->filler2 || text_req->ahslen) {
		DOLOG(logging::ll_error, "iscsi_pdu_text_reply::set", ses->get_endpoint_name(), "Invalid reserved fields");
		return false;
	}

	if (get_F() && get_C()) {
		DOLOG(logging::ll_error, "iscsi_pdu_text_reply::set", ses->get_endpoint_name(), "Invalid F and C flag combination (both set)");
		return false;
	}

	if (get_C() == false && get_TTT() != 0xffffffff) {
		DOLOG(logging::ll_error, "iscsi_pdu_text_reply::set", ses->get_endpoint_name(), "Invalid TTT and for C not set");
		return false;
	}

	return true;
}

std::vector<blob_t> iscsi_pdu_text_request::get() const
{
	return get_helper(text_req, nullptr, 0);
}

std::optional<iscsi_response_set> iscsi_pdu_text_request::get_response(scsi *const sd)
{
	iscsi_response_set response;
	auto reply_pdu = new iscsi_pdu_text_reply(ses);
	if (reply_pdu->set(*this, sd) == false) {
		delete reply_pdu;
		return std::nullopt;
	}
	response.responses.push_back(reply_pdu);

	return response;
}

/*--------------------------------------------------------------------------*/

iscsi_pdu_text_reply::iscsi_pdu_text_reply(session *const ses): iscsi_pdu_bhs(ses)
{
	assert(sizeof(*text_reply) == 48);
}

iscsi_pdu_text_reply::~iscsi_pdu_text_reply()
{
	delete [] text_reply_reply_data.first;
}

bool iscsi_pdu_text_reply::set(const iscsi_pdu_text_request & reply_to, scsi *const sd)
{
	const auto data = reply_to.get_data();
	if (data.has_value() == false)
		return false;
	auto kvs_in = data_to_text_array(data.value().first, data.value().second);
	enum { OK, INVALID_VALUE, NOT_SET } send_targets = NOT_SET;
	std::set<std::string> invalid_keys;

	for(const auto & kv: kvs_in) {
		auto parts = split(kv, "=");
		if (parts.size() < 2) {
			send_targets = INVALID_VALUE;  // value missing = protocol error
			break;
		}

		if (parts[0] == "SendTargets") {
			if (parts[1] == "All" || parts[1] == ses->get_target_name()) {
				send_targets = OK;
				break;
			}

			DOLOG(logging::ll_error, "iscsi_pdu_text_reply::set", ses->get_endpoint_name(), "SendTargets has unknown value (%s)", parts[1].c_str());
			send_targets = INVALID_VALUE;
		}
		else {
			invalid_keys.insert(parts[0]);
		}

		DOLOG(logging::ll_debug, "iscsi_pdu_text_reply::set", ses->get_endpoint_name(), "text request, responding to: %s", kv.c_str());
	}

	if (send_targets == OK || send_targets == NOT_SET) {
		std::vector<std::string> kvs;
		if (send_targets == OK) {
			kvs.push_back("TargetName="    + ses->get_target_name  ()       );
			kvs.push_back("TargetAddress=" + ses->get_local_address() + ",1");
		}
		for(auto & invalid_key: invalid_keys)
			kvs.push_back(invalid_key + "=NotUnderstood");
		auto temp = text_array_to_data(kvs);
		text_reply_reply_data.first  = temp.first;
		text_reply_reply_data.second = temp.second;

		*text_reply = { };
		set_bits(&text_reply->b1, 0, 6, o_text_resp);  // opcode, 0x24
		set_bits(&text_reply->b2, 7, 1, true);  // F
		text_reply->ahslen     = 0;
		text_reply->datalenH   = text_reply_reply_data.second >> 16;
		text_reply->datalenM   = text_reply_reply_data.second >>  8;
		text_reply->datalenL   = text_reply_reply_data.second      ;
		memcpy(text_reply->LUN, reply_to.get_LUN(), sizeof text_reply->LUN);
		text_reply->TTT        = 0xffffffff;  // because F=1
		text_reply->Itasktag   = reply_to.get_Itasktag();
		text_reply->StatSN     = my_HTONL(reply_to.get_ExpStatSN());
		text_reply->ExpCmdSN   = my_HTONL(ses->get_exp_cmd_sn() + 1);
		text_reply->MaxCmdSN   = my_HTONL(ses->get_exp_cmd_sn() + MAX_MSG_DEPTH);
	}
	else if (send_targets == INVALID_VALUE) {
		DOLOG(logging::ll_info, "iscsi_pdu_text_reply::set", ses->get_endpoint_name(), "text request, sending REJECT/PROTOCOL_ERROR");
		auto new_cmd_sn = ses->get_exp_cmd_sn();
		auto reject_pdu = generate_reject_pdu(reply_to, 0x04,
				reply_to.get_ExpStatSN(),
				ses->get_exp_cmd_sn(),
				ses->get_exp_cmd_sn() + MAX_MSG_DEPTH - 1, ses->get_header_digest());
		if (reject_pdu.has_value() == false)
			return false;
		static_assert(sizeof(__text_reply__) == 48);
		memcpy(text_reply, reject_pdu.value().data, sizeof(__text_reply__));
		text_reply_reply_data.second = 48;
		text_reply_reply_data.first  = new uint8_t[text_reply_reply_data.second]();
		memcpy(text_reply_reply_data.first, &reject_pdu.value().data[48], text_reply_reply_data.second);
		delete [] reject_pdu.value().data;
	}
	else {
		DOLOG(logging::ll_error, "iscsi_pdu_text_reply::set", ses->get_endpoint_name(), "internal error: unexpected case");
		return false;
	}

	return true;
}

std::vector<blob_t> iscsi_pdu_text_reply::get() const
{
	return get_helper(text_reply, text_reply_reply_data.first, text_reply_reply_data.second);
}

/*--------------------------------------------------------------------------*/

iscsi_pdu_logout_request::iscsi_pdu_logout_request(session *const ses): iscsi_pdu_bhs(ses)
{
	assert(sizeof(*logout_req) == 48);

	*logout_req = { };
}

bool iscsi_pdu_logout_request::set(const uint8_t *const in, const size_t n)
{
	if (iscsi_pdu_bhs::set(in, n) == false)
		return false;

	// TODO further validation

	return true;
}

std::vector<blob_t> iscsi_pdu_logout_request::get() const
{
	return get_helper(logout_req, nullptr, 0);
}

std::optional<iscsi_response_set> iscsi_pdu_logout_request::get_response(scsi *const sd)
{
	iscsi_response_set response;
	auto reply_pdu = new iscsi_pdu_logout_reply(ses);
	if (reply_pdu->set(*this) == false) {
		delete reply_pdu;
		return std::nullopt;
	}
	response.responses.push_back(reply_pdu);

	return response;
}

/*--------------------------------------------------------------------------*/

iscsi_pdu_logout_reply::iscsi_pdu_logout_reply(session *const ses): iscsi_pdu_bhs(ses)
{
	assert(sizeof(*logout_reply) == 48);
}

iscsi_pdu_logout_reply::~iscsi_pdu_logout_reply()
{
	delete [] logout_reply_reply_data.first;
}

bool iscsi_pdu_logout_reply::set(const iscsi_pdu_logout_request & reply_to)
{
	*logout_reply = { };
	set_bits(&logout_reply->b1, 0, 6, o_logout_resp);  // 0x26
	set_bits(&logout_reply->b2, 7, 1, true);
	logout_reply->Itasktag = reply_to.get_Itasktag();
	logout_reply->StatSN   = my_HTONL(reply_to.get_ExpStatSN());
	logout_reply->ExpCmdSN = my_HTONL(ses->get_exp_cmd_sn());
	logout_reply->MaxCmdSN = my_HTONL(ses->get_exp_cmd_sn());

	return true;
}

std::vector<blob_t> iscsi_pdu_logout_reply::get() const
{
	return get_helper(logout_reply, nullptr, 0);
}

/*--------------------------------------------------------------------------*/

iscsi_pdu_taskman_request::iscsi_pdu_taskman_request(session *const ses): iscsi_pdu_bhs(ses)
{
	assert(sizeof(*taskman_req) == 48);

	*taskman_req = { };
}

bool iscsi_pdu_taskman_request::set(const uint8_t *const in, const size_t n)
{
	if (iscsi_pdu_bhs::set(in, n) == false)
		return false;

	// TODO further validation

	return true;
}

std::vector<blob_t> iscsi_pdu_taskman_request::get() const
{
	return get_helper(taskman_req, nullptr, 0);
}

std::optional<iscsi_response_set> iscsi_pdu_taskman_request::get_response(scsi *const sd)
{
	uint8_t task_function = get_task_func();

	// logical unit reset, target warm reset, target cold reset
	if (task_function == 5 || task_function == 6 || task_function == 7) {
		DOLOG(logging::ll_debug, "iscsi_pdu_taskman_request::get_response", "-", "reset (%d)", task_function);

		// at least this:
		sd->unlock_device();
	}

	iscsi_response_set response;
	auto reply_pdu = new iscsi_pdu_taskman_reply(ses);
	if (reply_pdu->set(*this) == false) {
		delete reply_pdu;
		return std::nullopt;
	}
	response.responses.push_back(reply_pdu);

	return response;
}

/*--------------------------------------------------------------------------*/

iscsi_pdu_taskman_reply::iscsi_pdu_taskman_reply(session *const ses): iscsi_pdu_bhs(ses)
{
	assert(sizeof(*taskman_reply) == 48);
}

bool iscsi_pdu_taskman_reply::set(const iscsi_pdu_taskman_request & reply_to)
{
	*taskman_reply = { };
	set_bits(&taskman_reply->b1, 0, 6, o_scsi_taskmanr);  // 0x22
	set_bits(&taskman_reply->b2, 7, 1, true);
	taskman_reply->Itasktag = reply_to.get_Itasktag();
	taskman_reply->StatSN   = my_HTONL(reply_to.get_ExpStatSN());
	taskman_reply->ExpCmdSN   = my_HTONL(ses->get_exp_cmd_sn());
	taskman_reply->MaxCmdSN   = my_HTONL(ses->get_exp_cmd_sn() + MAX_MSG_DEPTH - 1);

	return true;
}

std::vector<blob_t> iscsi_pdu_taskman_reply::get() const
{
	return get_helper(taskman_reply, nullptr, 0);
}

std::optional<blob_t> generate_reject_pdu(const iscsi_pdu_bhs & about, const std::optional<uint8_t> reason,
		const std::optional<uint32_t> StatSN, const std::optional<uint32_t> ExpCmdSN,
		const std::optional<uint32_t> MaxCmdSN, const bool allow_digest)
{
	struct __reject__ {
		uint8_t  b1;
		// uint8_t  opcode    :  6;

		uint8_t  b2;
		// bool     reserved1 :  7;
		// bool     F         :  1;  // bit 7

		uint8_t  reason;
		uint8_t  reserved1;

		uint8_t  ahslen    :  8;  // total ahs length (units of four byte words including padding)
		uint32_t datalenH  :  8;  // data segment length (bytes, excluding padding) 23...16
		uint32_t datalenM  :  8;  // data segment length (bytes, excluding padding) 15...8
		uint32_t datalenL  :  8;  // data segment length (bytes, excluding padding) 7...0
		uint8_t  reserved2[8];
		uint32_t ffffffff  : 32;  // 0xffffffff
		uint32_t reserved3 : 32;
		uint32_t StatSN    : 32;
		uint32_t ExpCmdSN  : 32;
		uint32_t MaxCmdSN  : 32;
		uint32_t DataSN    : 32;
		uint32_t reserved4 : 32;
		uint32_t reserved5 : 32;

		uint8_t  problem_pdu[48];
	}  __attribute__((packed));

	static_assert(sizeof(__reject__) == 48 * 2);

	auto raw = about.get();
	if (raw.empty()) {
		DOLOG(logging::ll_error, "generate_reject_pdu", "-", "can't get data from original PDU");
		return std::nullopt;
	}
	__reject__ *reject = new __reject__();
	memcpy(reject->problem_pdu, raw[0].data, 48);
	for(auto & r: raw)
		delete [] r.data;
	reject->datalenL = 48;
	reject->ffffffff = 0xffffffff;

	set_bits(&reject->b1, 0, 6, iscsi_pdu_bhs::iscsi_bhs_opcode::o_reject);  // 0x3f
	set_bits(&reject->b2, 7, 1, true);

	if (reason.has_value())
		reject->reason = reason.value();
	else
		reject->reason = 0x09;  // (invalid PDU field)

	if (StatSN.has_value())
		reject->StatSN = my_HTONL(StatSN.value());
	if (ExpCmdSN.has_value())
		reject->ExpCmdSN = my_HTONL(ExpCmdSN.value());
	if (MaxCmdSN.has_value())
		reject->MaxCmdSN = my_HTONL(MaxCmdSN.value());

	size_t s = sizeof *reject;
	assert(s == 48 * 2);
	auto out { about.get_helper(reject, reject->problem_pdu, sizeof reject->problem_pdu, allow_digest)[0] };
	delete reject;
	return out;
}
