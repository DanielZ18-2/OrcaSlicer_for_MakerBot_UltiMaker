#include "UltiMaker.hpp"

#include <algorithm>
#include <boost/algorithm/string/classification.hpp>
#include <boost/algorithm/string/predicate.hpp>
#include <boost/algorithm/string/replace.hpp>
#include <boost/algorithm/string/split.hpp>
#include <boost/algorithm/string/trim.hpp>
#include <cstdlib>
#include <vector>
#include <cstdio>
#include <cassert>
#include <ctime>
#include <boost/format.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/cstdio.hpp>
#include <boost/nowide/fstream.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/json_parser.hpp>

#include <utility>
#include <exception>
#include <sstream>
#include <fstream>
#include <wx/frame.h>
#include <wx/event.h>
#include <wx/progdlg.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/string.h>
#include <wx/textctrl.h>
#include <wx/checkbox.h>

#include "PrintHost.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/format.hpp"
#include "Http.hpp"

#include <iostream>
#include <stdio.h>
#include <string>

namespace Slic3r {

// MakerBot / UltiMaker Fork: test() and the key request wait in the GUI
// thread, and curl has no total limit by default (Http.cpp,
// DEFAULT_TIMEOUT_MAX 0). Their requests get 10 s to connect, 30 s in all.
static constexpr long REQUEST_TIMEOUT_CONNECT = 10;
static constexpr long REQUEST_TIMEOUT_MAX     = 30;

// A timeout the way PrintHost::format_error() recognises it; it then answers
// with Upstream's translated PrintHost::timed_out_message().
static bool is_timeout(const std::string &error)
{
	return error.find("curl:Timeout was reached") != std::string::npos;
}

// MakerBot / UltiMaker Fork: the body of a GET that answers with a JSON
// string, without its quotes; empty on any error. Read without credentials:
// the API asks for them on PUT, POST and DELETE only.
static std::string get_api_string(const std::string &url)
{
	std::string value;
	Http::get(url)
		.timeout_connect(REQUEST_TIMEOUT_CONNECT)
		.timeout_max(REQUEST_TIMEOUT_MAX)
		.on_complete([&value](std::string body, unsigned) { value = body; })
		.on_error([&url](std::string, std::string error, unsigned status) {
			BOOST_LOG_TRIVIAL(info) << boost::format("UltiMaker: %1% not read: %2%, HTTP %3%") % url % error % status;
		})
		.perform_sync();
	boost::algorithm::trim(value);
	if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
		value = value.substr(1, value.size() - 2);
	return value;
}

// MakerBot / UltiMaker Fork: whether firmware version a ("5.2.11.20190503")
// is older than b, comparing the dot-separated numbers in turn.
static bool firmware_is_older(const std::string &a, const std::string &b)
{
	std::vector<std::string> pa, pb;
	boost::algorithm::split(pa, a, boost::is_any_of("."));
	boost::algorithm::split(pb, b, boost::is_any_of("."));
	for (size_t i = 0; i < std::max(pa.size(), pb.size()); ++i) {
		const long x = i < pa.size() ? std::strtol(pa[i].c_str(), nullptr, 10) : 0;
		const long y = i < pb.size() ? std::strtol(pb[i].c_str(), nullptr, 10) : 0;
		if (x != y)
			return x < y;
	}
	return false;
}

UltiMaker::UltiMaker(DynamicPrintConfig *config) :
	
	m_host(config->opt_string("print_host")),
	host(config->opt_string("print_host")),

    m_api_username(config->opt_string("printhost_user")),
	m_api_password(config->opt_string("printhost_password")),
	m_ssl_revoke_best_effort(config->opt_bool("printhost_ssl_ignore_revoke"))
{}

const char* UltiMaker::get_name() const { return "UltiMaker"; }

// Modified from OctoPrint::test in OctoPrint.cpp
bool UltiMaker::test(wxString &msg) const
{
	// Returns true on success, false on error.
	// If called with specific arg, just generate the auth creds.
	if (msg == "generate_auth_creds") {
		BOOST_LOG_TRIVIAL(debug) << "UltiMaker: test called with generate_auth_creds! Generating the auth credentials.";
		return this->generate_auth_creds(msg);
	}

	// Since the request is performed synchronously here,
    // it is ok to refer to `msg` from within the closure
	BOOST_LOG_TRIVIAL(debug) << boost::format("UltiMaker: Attempting to test machine");

    const char* name = get_name();

    bool res = true;
    auto url = get_base_url() + "/system/variant";

    BOOST_LOG_TRIVIAL(debug) << boost::format("%1%: Get system variant at: %2%") % name % url;

    auto http = Http::get(std::move(url));
    set_auth(http);
    http.timeout_connect(REQUEST_TIMEOUT_CONNECT).timeout_max(REQUEST_TIMEOUT_MAX);
    http.on_error([&](std::string body, std::string error, unsigned status) {
        BOOST_LOG_TRIVIAL(error) << boost::format("%1%: Error getting system variant: %2%, HTTP %3%, body: `%4%`") % name % error % status % body;
        res = false;
        msg = format_error(body, error, status);
        })
        .on_complete([name, &res](std::string body, unsigned) {
            BOOST_LOG_TRIVIAL(debug) << boost::format("%1%: Got system variant: %2%") % name % body;

			// MakerBot / UltiMaker Fork: every UltiMaker answers with its own
			// variant as a JSON string. The API description lists "Ultimaker 3",
			// "Ultimaker 3 extended" and "Ultimaker S5" only, and the old check let
			// no S3, S7, S8 or Factor 4 pass. Cura tells the models apart by the
			// BOM number in /api/v1/system, not by this name.
			res = boost::icontains(body, "ultimaker");
        })
#ifdef WIN32
        .ssl_revoke_best_effort(m_ssl_revoke_best_effort)
        .on_ip_resolve([&](std::string address) {
            // Workaround for Windows 10/11 mDNS resolve issue, where two mDNS resolves in succession fail.
            // Remember resolved address to be reused at successive REST API call.
            msg = GUI::from_u8(address);
        })
#endif // WIN32
        .perform_sync();


	// MakerBot / UltiMaker Fork: without stored credentials the jobs go to the
	// print queue (upload_to_print_queue), which needs none; the test then
	// asks for that queue instead of checking credentials.
	m_print_queue = false;
	if (!has_auth_creds()) {
		if (res)
			res = m_print_queue = test_print_queue(msg);
	} else {
		BOOST_LOG_TRIVIAL(debug) << boost::format("%1%: Testing auth.") % name;
		std::string auth_result = test_auth();
		if ( !boost::starts_with(auth_result,"OK") ) { msg = GUI::from_u8(auth_result); res = false; };
		BOOST_LOG_TRIVIAL(debug) << boost::format("%1%: Auth test result: %2%") % name % auth_result;
	}

	// MakerBot / UltiMaker Fork: newer firmware is reported with the test,
	// as Cura's FirmwareUpdateChecker reports it. The printer names the
	// version it runs (GET /system/firmware) and the one its stable release
	// path offers (GET /system/firmware/stable, "the version available for
	// updating to"). Nothing is installed from here.
	m_firmware_note.clear();
	if (res) {
		const std::string running   = get_api_string(get_base_url() + "/system/firmware");
		const std::string available = get_api_string(get_base_url() + "/system/firmware/stable");
		BOOST_LOG_TRIVIAL(info) << boost::format("%1%: firmware %2%, stable %3%") % name % running % available;
		if (!running.empty() && !available.empty() && firmware_is_older(running, available))
			// TRN %1% is the firmware version on the printer, %2% the newer one it offers.
			m_firmware_note = GUI::format(_u8L("The printer runs firmware %1%; version %2% is available. Update it on the printer."),
			                              running, available);
	}
    return res;
}


wxString UltiMaker::get_test_ok_msg () const
{
	// MakerBot / UltiMaker Fork: with what the last test() found out.
	wxString text = _L("Connection to UltiMaker works correctly.");
	if (m_print_queue)
		text += "\n\n" + _L("Jobs go to the print queue of the printer.");
	if (!m_firmware_note.empty())
		text += "\n\n" + GUI::from_u8(m_firmware_note);
	return text;
}

// MakerBot / UltiMaker Fork: the print queue answers GET
// /cluster-api/v1/printers with the list of its printers, as Cura's
// ClusterApiClient.getPrinters reads it, without credentials.
bool UltiMaker::test_print_queue(wxString &msg) const
{
	// TRN "Generate API Key" is the button of the physical printer dialog.
	const wxString no_queue = _L("The printer offers no print queue (cluster API). Use \"Generate API Key\" to send jobs to it over the network.");
	bool res = false;
	Http::get(get_host_url() + "/cluster-api/v1/printers")
		.timeout_connect(REQUEST_TIMEOUT_CONNECT)
		.timeout_max(REQUEST_TIMEOUT_MAX)
		.on_complete([&](std::string body, unsigned) {
			boost::algorithm::trim(body);
			res = !body.empty() && body.front() == '[';
			if (!res)
				msg = no_queue;
		})
		.on_error([&](std::string body, std::string error, unsigned status) {
			BOOST_LOG_TRIVIAL(error) << boost::format("UltiMaker: print queue not reached: %1%, HTTP %2%, body: `%3%`") % error % status % body;
			msg = status == 404 ? no_queue : format_error(body, error, status);
		})
		.perform_sync();
	BOOST_LOG_TRIVIAL(info) << "UltiMaker: print queue " << (res ? "found" : "not found");
	return res;
}

wxString UltiMaker::get_test_failed_msg (wxString &msg) const
{
    return GUI::from_u8((boost::format("%s: %s")
                    % _u8L("Could not connect to UltiMaker")
                    % std::string(msg.ToUTF8())).str());
}


#pragma region Auth
// Modified from PrusaLink::set_auth in OctoPrint.cpp
void UltiMaker::set_auth(Http& http) const
{
    // MakerBot / UltiMaker Fork: no user or key in the log, see generate_auth_creds().
    BOOST_LOG_TRIVIAL(debug) << "UltiMaker: set_auth, digest credentials set";
    http.auth_digest(m_api_username, m_api_password);
}


bool UltiMaker::has_auth_creds() const{
	// True if has authentication credentials, false otherwise
	return (!m_api_username.empty()) && (!m_api_password.empty());
}


bool UltiMaker::is_authorized(bool *timed_out) const{

	BOOST_LOG_TRIVIAL(debug) << boost::format("UltiMaker: is_authorized() checking if creds are valid.");

    const char* name = get_name();

    bool rtn = false;
    if (timed_out != nullptr)
        *timed_out = false;
    auto url = get_base_url() + "/auth/verify";

    auto http = Http::get(std::move(url));
    set_auth(http);
    http.timeout_connect(REQUEST_TIMEOUT_CONNECT).timeout_max(REQUEST_TIMEOUT_MAX);
    http.on_error([&](std::string body, std::string error, unsigned status) {
        BOOST_LOG_TRIVIAL(error) << boost::format("%1%: Error verifying credentials: %2%, HTTP %3%, body: `%4%`") % name % error % status % body;

		if (status == 403 || body == "{\"message\": \"Authorization required.\"}") {
			rtn = false;
		}
		if (timed_out != nullptr && is_timeout(error))
			*timed_out = true;
        })
        .on_complete([&](std::string body, unsigned) {
            // MakerBot / UltiMaker Fork: url was moved into the request above.
            BOOST_LOG_TRIVIAL(debug) << "UltiMaker: auth/verify completed without error";
            BOOST_LOG_TRIVIAL(debug) << boost::format("%1%: Got credential verification: %2%") % name % body;
            BOOST_LOG_TRIVIAL(debug) << boost::format("%1%: [auth] rtn=%2%") % name % rtn; // DEBUG

            try {
				// Validate that response is correct
				rtn = (boost::starts_with(body, "\"ok\"") || body == "{\"message\": \"ok\"}");
            }
            catch (const std::exception &) {
                rtn = false;
				BOOST_LOG_TRIVIAL(error) << boost::format("%1%: is_authorized Caught error") % name;
            }
        })
#ifdef WIN32
        .ssl_revoke_best_effort(m_ssl_revoke_best_effort)
        .on_ip_resolve([&](std::string address) {
            // Workaround for Windows 10/11 mDNS resolve issue, where two mDNS resolves in succession fail.
            // Remember resolved address to be reused at successive REST API call.
            // msg = GUI::from_u8(address);
        })
#endif // WIN32
        .perform_sync();
	
	BOOST_LOG_TRIVIAL(debug) << boost::format("%1%: [auth] rtn=%2%") % name % rtn;
	return rtn;
}




std::string UltiMaker::auth_status() const{
	// returns 'authorized', 'unauthorized', or 'waiting', or 'ERROR: unknown value' on a different output

	BOOST_LOG_TRIVIAL(debug) << boost::format("UltiMaker: auth_status() verifying credentials.");

    const char* name = get_name();

	std::string rtn = "ERROR: unknown value";
    auto url = get_base_url() + "/auth/check/" + m_api_username;

    auto http = Http::get(std::move(url));
    set_auth(http);
    http.timeout_connect(REQUEST_TIMEOUT_CONNECT).timeout_max(REQUEST_TIMEOUT_MAX);
    http.on_error([&](std::string body, std::string error, unsigned status) {
        BOOST_LOG_TRIVIAL(error) << boost::format("%1%: Error verifying credentials: %2%, HTTP %3%, body: `%4%`") % name % error % status % body;
        if (is_timeout(error))
            rtn = "timeout";
        })
        .on_complete([&](std::string body, unsigned) {
            // MakerBot / UltiMaker Fork: the address holds the digest user, so it
            // stays out of the log (and url was moved into the request above).
            BOOST_LOG_TRIVIAL(debug) << "UltiMaker: auth/check/*** completed without error";
            BOOST_LOG_TRIVIAL(debug) << boost::format("%1%: Got credential verification: %2%") % name % body;

            try {
				if (body == "{\"message\": \"unknown\"}") { rtn = "waiting";}
				if (body == "{\"message\": \"authorized\"}"  ) {rtn = "authorized";}
				if (body == "{\"message\": \"unauthorized\"}") {rtn = "unauthorized";}

            }
            catch (const std::exception &) {
				BOOST_LOG_TRIVIAL(error) << boost::format("%1%: auth_status Caught error") % name;
            }
        })
#ifdef WIN32
        .ssl_revoke_best_effort(m_ssl_revoke_best_effort)
        .on_ip_resolve([&](std::string address) {
            // Workaround for Windows 10/11 mDNS resolve issue, where two mDNS resolves in succession fail.
            // Remember resolved address to be reused at successive REST API call.
            // msg = GUI::from_u8(address);
        })
#endif // WIN32
        .perform_sync();
	
	if (boost::starts_with(rtn, "ERROR")) { BOOST_LOG_TRIVIAL(warning) << boost::format("%1%: [auth][auth_status] Unknown value encountered in api/v1/auth/check") % name;}
	return rtn;
}



bool UltiMaker::generate_auth_creds(wxString &msg) const {
	// Returns true if no error, false otherwise.

	BOOST_LOG_TRIVIAL(debug) << "UltiMaker: generate_auth_creds called!";
	bool ret = true;
	/*
		The auth POST request returns json of the form
		{
  			"id": "string",
  			"key": "string"
		}
		where id is the m_api_username and key is the m_api_password
	*/
	const std::string name = get_name();
	std::string application = "OrcaSlicer";
	std::string application_key = "application";
	std::string user = "OrcaSlicer";
	std::string user_key = "user";
	std::string exclusionKey = "OrcaSlicer";
	// MakerBot / UltiMaker Fork: the API description names the field
	// "exclusion_key". With it a new OrcaSlicer key replaces the previous
	// one on the printer instead of adding another.
	std::string exclusionKey_key = "exclusion_key";
    auto url = get_base_url() + "/auth/request";
    auto http = Http::post(std::move(url));
    http.timeout_connect(REQUEST_TIMEOUT_CONNECT).timeout_max(REQUEST_TIMEOUT_MAX);

	// Note: the body/form cannot be blank or OrcaSlicer's Http library crashes on perform_sync()
	http.form_clear();
	http.mime_form_add_text(application_key,application);
	http.mime_form_add_text(user_key,user);
	http.mime_form_add_text(exclusionKey_key,exclusionKey);

    http.on_error([name, &msg, &ret](std::string body, std::string error, unsigned status) {
        BOOST_LOG_TRIVIAL(error) << boost::format("%1%: Error generating credentials: %2%, HTTP %3%, body: `%4%`") % name % error % status % body;
        msg = is_timeout(error) ? timed_out_message() : _L("Error generating credentials! See the log for details.");
		ret = false;
        })
        .on_complete([name, &msg, &ret](std::string body, unsigned) {
            // MakerBot / UltiMaker Fork: the body is the new user and key. With
            // them anybody can send jobs to the printer, and a log goes along
            // with bug reports, so it records only that the request went through.
            BOOST_LOG_TRIVIAL(debug) << boost::format("%1%: POST request completed without error") % name;

			std::stringstream sin(body);
			boost::property_tree::ptree pt;

    		try {
				// Parse JSON into property tree
				boost::property_tree::read_json(sin, pt);
				// Extract the keys from the json
				std::string id  = pt.get<std::string>("id", "");
				std::string key = pt.get<std::string>("key", "");
				BOOST_LOG_TRIVIAL(debug) << "UltiMaker: Got id and key.";

				if (id.empty() || key.empty()) {
					BOOST_LOG_TRIVIAL(error) << boost::format("%1%: Either ID or KEY is empty.") % name;
					// TRN %1% and %2% are the ID and KEY returned by the printer.
					msg = GUI::format_wxstr(_L("ERROR: Either ID or KEY is empty. ID=%1% KEY=%2%"), id, key);
					ret = false;
				} else {
					BOOST_LOG_TRIVIAL(info) << boost::format("%1%: ID and KEY are both present. Setting message appropriately.") % name;
					// TRN Generated API credentials. %1% is the username, %2% the password.
					msg = GUI::format_wxstr(_L("Username: %1%  Password: %2%"), id, key);
				}
            }
            catch (const std::exception & e) {
				BOOST_LOG_TRIVIAL(error) << boost::format("%1%: generate_auth_creds Caught error") % name;
				BOOST_LOG_TRIVIAL(error) << "Json parse err: " << e.what();
				ret = false;
            }
        })
#ifdef WIN32
        .ssl_revoke_best_effort(m_ssl_revoke_best_effort)
        .on_ip_resolve([&](std::string address) {
            // Workaround for Windows 10/11 mDNS resolve issue, where two mDNS resolves in succession fail.
            // Remember resolved address to be reused at successive REST API call.
            // msg = GUI::from_u8(address);
        })
#endif // WIN32
        .perform_sync();

	
	// Wait for user to authorize on the physical machine
	BOOST_LOG_TRIVIAL(debug) << "UltiMaker: generate_auth_creds done! ret=" << ret;
	return ret;
}



std::string UltiMaker::test_auth() const {
	/* 
	Used in UltiMaker::test(), creates creds if they don't already
	exist, and returns various error strings if errors.
	Returns "OK" if no errors and creds are valid.
	*/
	const char* name = get_name();
	BOOST_LOG_TRIVIAL(debug) << boost::format("%1%: Testing for presence of auth creds...") % name;

	// Auth credentials are alreay existing (user-entered)
	if (has_auth_creds()) {
		BOOST_LOG_TRIVIAL(debug) << boost::format("%1%: Has auth credentials. Testing validity...") % name;

		std::string auth_stat = auth_status();
		BOOST_LOG_TRIVIAL(debug) << boost::format("%1%: auth_status returned %2%") % name % auth_stat;
		// MakerBot / UltiMaker Fork: set by is_authorized() below, so that a
		// timeout there is not reported as invalid credentials.
		bool verify_timed_out = false;

		if (auth_stat == "timeout") {
			return GUI::into_u8(timed_out_message());

		} else if (auth_stat == "waiting") {
			BOOST_LOG_TRIVIAL(info) << boost::format("%1%: Auth credentials are waiting for user approval at the physical machine.") % name;
			return _u8L("Authentication credentials are waiting for approval. Please approve access via the dialog box on the printer's screen.");

		} else if (auth_stat == "authorized" && is_authorized(&verify_timed_out)) {
			BOOST_LOG_TRIVIAL(info) << boost::format("%1%: Auth credentials are valid. Returning OK") % name;
			return "OK";

		} else if (verify_timed_out) {
			return GUI::into_u8(timed_out_message());

		} else {
			BOOST_LOG_TRIVIAL(warning) << boost::format("%1%: Auth credentials are INVALID. auth_status returned %2%") % name % auth_stat;
			return _u8L("Invalid authentication credentials");
		}

	} else { // Auth credentials do not exist
		BOOST_LOG_TRIVIAL(info) << boost::format("%1%: Auth credentials do NOT already exist. Returning error string.") % name;
		return _u8L("Error: No authentication credentials found!");
	}

}

#pragma endregion Auth


int UltiMaker::getPrintTime(std::string filepath) const {
	// Get the total print time in seconds from the provided gcode filepath
	// MakerBot / UltiMaker Fork: the path is UTF-8; boost::nowide opens it as
	// such on Windows too (a temporary file under a user name with umlauts).
	boost::nowide::ifstream file_in(filepath);
	std::string line;
	int ret = 0;
	bool found = false;
	int h = 0;
	int m = 0;
	int s = 0;

	if (file_in.is_open()){
		while (getline(file_in, line) && !found) {
			if (boost::starts_with(line, "; estimated printing time (normal mode) =")) {
				if (sscanf(line.c_str(), "; estimated printing time (normal mode) = %dh %dm %ds", &h, &m, &s) == 3) {
					ret = 3600*h + 60*m + s;
					BOOST_LOG_TRIVIAL(warning) << boost::format("UltiMaker: Hours=%1% Minutes=%2% Seconds=%3% Total Seconds=%4%") % h % m % s % ret;
					found = true;
				} else if (sscanf(line.c_str(), "; estimated printing time (normal mode) = %dm %ds", &m, &s) == 2) {
					ret = 60*m + s;
					BOOST_LOG_TRIVIAL(warning) << boost::format("UltiMaker: No Hours, Minutes=%1% Seconds=%2% Total Seconds=%3%") % m % s % ret;
					found = true;
				} else {
					BOOST_LOG_TRIVIAL(warning) << boost::format("UltiMaker: ERROR: sscanf error while getting total print time, no vars assigned.");
				}
			}
		}
    } else {
		BOOST_LOG_TRIVIAL(error) << boost::format("UltiMaker postprocessing ERROR: file %1% or file %2% was unable to open!") % filepath % (filepath+".temp");
		return 0;
	}

	if (!found) {
		BOOST_LOG_TRIVIAL(error) << boost::format("UltiMaker: Print time estimate not found!!");
	}

	file_in.close();

	return ret;
}


bool UltiMaker::makeGriffinCompatible(std::string filepath) const {
	// Modifies the header of the given file path to remove the double colon
	// at the timestamp because >1 colons in a line makes UltiMakers crash.

	// Opening and modifying files code was modified from https://www.w3resource.com/cpp-exercises/file-handling/cpp-file-handling-exercise-6.php
	std::string file_temp = filepath+".temp";
	// MakerBot / UltiMaker Fork: UTF-8 paths, see getPrintTime().
	boost::nowide::ifstream file_in(filepath);
	boost::nowide::ofstream file_out(file_temp);
	std::string line;
	bool write_on = false;

	if (file_in.is_open() && file_out.is_open()){
		while (getline(file_in, line)) {

			if (write_on) {
				if (boost::starts_with(line, "; generated by OrcaSlicer")) {
					boost::replace_all(line, ":", "-"); // Replace the colons in the date with dashes to prevent printer crash.
				}

				// UM machines need total print time in seconds.
				if (boost::starts_with(line, ";PRINT.TIME:")) {
					file_out << ";PRINT.TIME:"<< getPrintTime(filepath) << "\n";
				
				} else {	
					file_out << line << "\n"; // Write the modified line to the output file
				}

			} else if (boost::starts_with(line, ";START_OF_HEADER")) {
				write_on = true;
				file_out << line << "\n";
			}
    	}
	} else {
		BOOST_LOG_TRIVIAL(error) << boost::format("UltiMaker: file %1% or file %2% was unable to open!") % filepath % (filepath+".temp");
		return false;
	}

	if (!write_on) {
		BOOST_LOG_TRIVIAL(warning) << boost::format("UltiMaker: while postprocessing to make compatible with Griffin, headers not found!");
	}

	file_in.close();
	file_out.close();

	// Now replace the upload file with the temp one
	// MakerBot / UltiMaker Fork: rename_file() takes the UTF-8 path on every
	// system and replaces the old file. std::remove and std::rename read the
	// path in the ANSI code page on Windows, and a failure went unnoticed,
	// leaving the upload without its file.
	if (const std::error_code ec = rename_file(file_temp, filepath)) {
		BOOST_LOG_TRIVIAL(error) << boost::format("UltiMaker: could not replace %1% with %2%: %3%") % filepath % file_temp % ec.message();
		boost::nowide::remove(file_temp.c_str());
		return false;
	}
	return true;
}


// MakerBot / UltiMaker Fork: a .ufp is a finished UltiMaker package, a zip
// that holds the G-code. Rewritten line by line from ";START_OF_HEADER" on, it
// would come out empty: a zip has no such line. Told by its signature, so a
// renamed package is recognised too.
static bool is_ufp_package(const boost::filesystem::path& path)
{
	// path.string() is UTF-8 (boost::nowide::nowide_filesystem() at start-up).
	boost::nowide::ifstream in(path.string(), std::ios::binary);
	char magic[4] = {0, 0, 0, 0};
	return in.read(magic, 4) && magic[0] == 'P' && magic[1] == 'K' && magic[2] == 3 && magic[3] == 4;
}

bool UltiMaker::upload(PrintHostUpload upload_data, ProgressFn prorgess_fn, ErrorFn error_fn, InfoFn info_fn) const
{
	// MakerBot / UltiMaker Fork: an UltiMaker prints every file it gets over
	// the network. POST /api/v1/print_job starts the job, and the print queue
	// knows no upload without a job either: Cura's ClusterApiClient has no
	// request that stores a file, its only upload creates a print job
	// (LocalClusterOutputDevice._startPrintJobUpload). "Upload" would print
	// all the same, so it is refused before anything is changed or sent.
	if (upload_data.post_action != PrintHostPostUploadAction::StartPrint) {
		BOOST_LOG_TRIVIAL(warning) << "UltiMaker: [upload] refused, the printer cannot store a file without printing it";
		error_fn(_L("UltiMaker printers print every file sent over the network and cannot store it. Use \"Upload and Print\"."));
		return false;
	}

	// Preprocess the file so the machine doesn't crash
	if (is_ufp_package(upload_data.source_path)) {
		BOOST_LOG_TRIVIAL(info) << "UltiMaker: [upload] .ufp package, sent unchanged.";
	} else if (makeGriffinCompatible(upload_data.source_path.string())) {
		BOOST_LOG_TRIVIAL(info) << "UltiMaker: [upload] Griffin compatibility appeared successful.";
	} else {
		BOOST_LOG_TRIVIAL(warning) << "UltiMaker: [upload] Griffin compatibility FAILED.";
		// MakerBot / UltiMaker Fork: without a message the upload queue never
		// learns that the job has ended (PrintHostJobQueue::priv::perform_job).
		error_fn(_L("File upload failed, please try again."));
		return false;
	}

	// MakerBot / UltiMaker Fork: without digest credentials the job goes to
	// the print queue of the printer, the way Cura sends it.
	if (!has_auth_creds())
		return upload_to_print_queue(upload_data, prorgess_fn, error_fn);

	wxString connect_msg;
	auto connectionType = connect(connect_msg);
	if (connectionType == ConnectionType::error) {
		BOOST_LOG_TRIVIAL(warning) << boost::format("UltiMaker: [upload] connectionType is of type error!");
		error_fn(std::move(connect_msg));
		return false;
	}

	bool res = true;
	bool dsf = (connectionType == ConnectionType::dsf);

	auto upload_cmd = get_upload_url(upload_data.upload_path.string(), connectionType);
	BOOST_LOG_TRIVIAL(debug) << boost::format("UltiMaker: Uploading file %1%, filepath: %2%, post_action: %3%, command: %4%")
		% upload_data.source_path
		% upload_data.upload_path
		% int(upload_data.post_action)
		% upload_cmd;

	auto http = (dsf ? Http::put(std::move(upload_cmd)) : Http::post(std::move(upload_cmd)));
	http.form_add("jobname",upload_data.upload_path.string());
	http.form_add_file("file", upload_data.source_path, upload_data.upload_path.string());

	set_auth(http);
	http.on_complete([&](std::string body, unsigned status) {
			BOOST_LOG_TRIVIAL(debug) << boost::format("UltiMaker: File uploaded: HTTP %1%: %2%") % status % body;

			int err_code = dsf ? (status == 201 ? 0 : 1) : get_err_code_from_body(body);
			if (err_code != 0) {
				BOOST_LOG_TRIVIAL(error) << boost::format("UltiMaker: Request completed but error code was received: %1%") % err_code;
				error_fn(format_error(body, _u8L("Unknown error occurred"), 0));
				res = false;
			} else if (upload_data.post_action == PrintHostPostUploadAction::StartPrint) {
				wxString errormsg;
				res = start_print(errormsg, upload_data.upload_path.string(), connectionType);
				if (! res) {
					error_fn(std::move(errormsg));
				}
			}
		})
		.on_error([&](std::string body, std::string error, unsigned status) {
			BOOST_LOG_TRIVIAL(error) << boost::format("UltiMaker: Error uploading file: %1%, HTTP %2%, body: `%3%`") % error % status % body;
			error_fn(format_error(body, error, status));
			res = false;
		})
		.on_progress([&](Http::Progress progress, bool &cancel) {
			prorgess_fn(std::move(progress), cancel);
			if (cancel) {
				// Upload was canceled
				BOOST_LOG_TRIVIAL(info) << "UltiMaker: Upload canceled";
				res = false;
			}
		})
		.perform_sync();

	disconnect(connectionType);

	return res;
}

// MakerBot / UltiMaker Fork: Cura's LAN path. Cura's UM3NetworkPrinting
// plugin (LocalClusterOutputDevice._startPrintJobUpload) posts the package to
// /cluster-api/v1/print_jobs/ as a form with the parts "owner" and "file" and
// without digest credentials; the printer puts the job in its print queue.
// Cura sends "user@<computer name>" as owner; a fixed name keeps the computer
// name off the printer. There is no "upload only" on this path, every job is
// printed.
bool UltiMaker::upload_to_print_queue(const PrintHostUpload &upload_data, ProgressFn progress_fn, ErrorFn error_fn) const
{
	const std::string base = get_host_url();
	const std::string filename = upload_data.upload_path.filename().string();
	BOOST_LOG_TRIVIAL(info) << "UltiMaker: [upload] to the print queue of the printer: " << filename;

	bool res = true;
	auto http = Http::post(base + "/cluster-api/v1/print_jobs/");
	http.form_add("owner", "OrcaSlicer")
		.form_add_file("file", upload_data.source_path, filename)
		.on_complete([&](std::string body, unsigned status) {
			BOOST_LOG_TRIVIAL(debug) << boost::format("UltiMaker: print queue took the job: HTTP %1%: %2%") % status % body;
		})
		.on_error([&](std::string body, std::string error, unsigned status) {
			BOOST_LOG_TRIVIAL(error) << boost::format("UltiMaker: print queue refused the job: %1%, HTTP %2%, body: `%3%`") % error % status % body;
			error_fn(format_error(body, error, status));
			res = false;
		})
		.on_progress([&](Http::Progress progress, bool &cancel) {
			progress_fn(std::move(progress), cancel);
			if (cancel) {
				BOOST_LOG_TRIVIAL(info) << "UltiMaker: Upload canceled";
				res = false;
			}
		})
		.perform_sync();
	return res;
}

UltiMaker::ConnectionType UltiMaker::connect(wxString &msg) const
{
	BOOST_LOG_TRIVIAL(info) << boost::format("UltiMaker: Attempting to connect");
	
	auto res = ConnectionType::error;
	auto url = get_connect_url();

	BOOST_LOG_TRIVIAL(debug) << boost::format("UltiMaker: Connecting to url %1%") % url;

	auto http = Http::get(std::move(url));
	set_auth(http);

	// MakerBot / UltiMaker Fork: a failed request is an error. Duet's code
	// asked a second time without credentials and took an answer as Duet's
	// DSF API; the upload then went with PUT to ".../machine/file/gcodes",
	// which an UltiMaker does not have.
	http.on_error([&](std::string body, std::string error, unsigned status) {
			BOOST_LOG_TRIVIAL(error) << boost::format("UltiMaker: Error connecting: %1%, HTTP %2%, body: `%3%`") % error % status % body;
			msg = format_error(body, error, status);
		})
		.on_complete([&](std::string body, unsigned) {
			BOOST_LOG_TRIVIAL(debug) << boost::format("UltiMaker: Got: %1%") % body;

			int err_code = get_err_code_from_body(body);
			switch (err_code) {
				case 0:
					res = ConnectionType::rrf;
					break;
				case 1:
					msg = format_error(body, _u8L("Wrong password"), 0);
					break;
				case 2:
					msg = format_error(body, _u8L("Could not get resources to create a new connection"), 0);
					break;
				default:
					msg = format_error(body, _u8L("Unknown error occurred"), 0);
					break;
			}

		})
		.perform_sync();

	return res;
}

void UltiMaker::disconnect(ConnectionType connectionType) const
{
	// MakerBot / UltiMaker Fork: an UltiMaker keeps no session. What stood
	// here was Duet's rr_disconnect, sent to ".../api/v1rr_disconnect", an
	// address the printer does not know.
	(void) connectionType;
}


#pragma region Get Constants
std::string UltiMaker::get_upload_url(const std::string &filename, ConnectionType connectionType) const
{
    assert(connectionType != ConnectionType::error);

	if (connectionType == ConnectionType::dsf) {
		return (boost::format("%1%/machine/file/gcodes/%2%")
				% get_base_url()
				% Http::url_encode(filename)).str();
	} else {
		return get_base_url()+"/print_job";
	}
}

std::string UltiMaker::get_status_url() const
{
	return (boost::format("%1%/printer/status") % get_base_url()).str();
}

std::string UltiMaker::get_connect_url() const
{
	return (boost::format("%1%/printer/status") % get_base_url()).str();
}

// MakerBot / UltiMaker Fork: every request goes through here. A host given
// with "/" at the end lost "/api/v1" (Duet's base URL ended there), and the
// requests that wrote "http://<host>/api/v1" themselves broke on a host
// given with "http://".
std::string UltiMaker::get_base_url() const
{
	return get_host_url() + "/api/v1";
}

// MakerBot / UltiMaker Fork: "http://<host>" without "/" at the end, the
// root of the UltiMaker API and of the print queue (cluster API) alike.
std::string UltiMaker::get_host_url() const
{
	std::string base = host;
	while (!base.empty() && base.back() == '/')
		base.pop_back();
	if (base.find("http://") != 0 && base.find("https://") != 0)
		base = "http://" + base;
	return base;
}

std::string UltiMaker::timestamp_str() const
{
	enum { BUFFER_SIZE = 32 };

	auto t = std::time(nullptr);
	auto tm = *std::localtime(&t);

	char buffer[BUFFER_SIZE];
	std::strftime(buffer, BUFFER_SIZE, "time=%Y-%m-%dT%H:%M:%S", &tm);

	return std::string(buffer);
}

#pragma endregion Get Constants

bool UltiMaker::start_print(wxString &msg, const std::string &filename, ConnectionType connectionType) const
{
    assert(connectionType != ConnectionType::error);

	bool res = false;
	bool dsf = (connectionType == ConnectionType::dsf);

	// MakerBot / UltiMaker Fork: POST /api/v1/print_job has started the job
	// already; the UltiMaker API has no separate start command. The request
	// below is Duet's M32 and went to ".../api/v1rr_gcode", so "Upload and
	// print" reported an error after a successful upload.
	if (!dsf) {
		(void) msg;
		BOOST_LOG_TRIVIAL(info) << "UltiMaker: the printer starts the job on upload, no start request sent for " << filename;
		return true;
	}

	auto url = dsf
		? (boost::format("%1%machine/code") % get_base_url()).str()
		: (boost::format("%1%rr_gcode?gcode=M32%%20\"0:/gcodes/%2%\"") % get_base_url() % Http::url_encode(filename)).str();

	auto http = (dsf ? Http::post(std::move(url)) : Http::get(std::move(url)));
	set_auth(http);
	if (dsf) {
		http.set_post_body(
				(boost::format("M32 \"0:/gcodes/%1%\"") % filename).str()
				);
	}
	http.on_error([&](std::string body, std::string error, unsigned status) {
			BOOST_LOG_TRIVIAL(error) << boost::format("UltiMaker: Error starting print: %1%, HTTP %2%, body: `%3%`") % error % status % body;
			msg = format_error(body, error, status);
		})
		.on_complete([&](std::string body, unsigned) {
			BOOST_LOG_TRIVIAL(debug) << boost::format("UltiMaker: Got: %1%") % body;
			res = true;
		})
		.perform_sync();

	return res;
}

}
