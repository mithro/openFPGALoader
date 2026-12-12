// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2025 Tim Ansell <me@mith.ro>
 *
 * TinyTapeout FPGA Demo Board support via MicroPython raw REPL.
 * Programs the iCE40UP5K FPGA through the RP2350B running MicroPython.
 */

#include "ttMicropython.hpp"

#if defined(_WIN32) || defined(_WIN64)
#include <setupapi.h>
#include <initguid.h>
#include <ntddser.h>
#include <cfgmgr32.h>
#pragma comment(lib, "setupapi.lib")
#else
#include <fcntl.h>
#include <sys/select.h>
#include <termios.h>
#include <unistd.h>
#include <dirent.h>
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <vector>

#include "display.hpp"
#include "progressBar.hpp"

/* Cross-platform millisecond sleep */
static void sleep_ms(int ms)
{
#if defined(_WIN32) || defined(_WIN64)
	Sleep(ms);
#else
	usleep(ms * 1000);
#endif
}

/* ─── Base64 encoding table ─── */
static const char b64_table[] =
	"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static std::string base64_encode(const uint8_t *data, size_t len)
{
	std::string out;
	out.reserve(((len + 2) / 3) * 4);
	for (size_t i = 0; i < len; i += 3) {
		uint32_t n = static_cast<uint32_t>(data[i]) << 16;
		if (i + 1 < len) n |= static_cast<uint32_t>(data[i + 1]) << 8;
		if (i + 2 < len) n |= static_cast<uint32_t>(data[i + 2]);
		out.push_back(b64_table[(n >> 18) & 0x3F]);
		out.push_back(b64_table[(n >> 12) & 0x3F]);
		out.push_back((i + 1 < len) ? b64_table[(n >> 6) & 0x3F] : '=');
		out.push_back((i + 2 < len) ? b64_table[n & 0x3F] : '=');
	}
	return out;
}

/* ═══════════════════════════════════════════════════════════════════════════
 *  Constructor / Destructor
 * ═══════════════════════════════════════════════════════════════════════════ */

TTMicropython::TTMicropython(const std::string &filename,
                             const std::string &file_type,
                             const std::string &serial_port,
                             bool write_flash, bool verify, int8_t verbose)
    :
#if defined(_WIN32) || defined(_WIN64)
      _serial_handle(INVALID_HANDLE_VALUE),
#else
      _fd(-1),
#endif
      _filename(filename),
      _file_type(file_type),
      _serial_port(serial_port),
      _write_flash(write_flash),
      _verify(verify),
      _verbose(verbose),
      _in_raw_repl(false)
{
}

TTMicropython::~TTMicropython()
{
	if (_in_raw_repl) {
		try { exitRawRepl(); } catch (...) {}
	}
	closeSerial();
}

/* ═══════════════════════════════════════════════════════════════════════════
 *  Serial port – platform abstraction
 * ═══════════════════════════════════════════════════════════════════════════ */

#if defined(_WIN32) || defined(_WIN64)

/* ── Windows serial implementation ── */

void TTMicropython::openSerial(const std::string &port)
{
	/* Windows COM ports above COM9 need the \\.\COMx prefix */
	std::string dev = port;
	if (dev.find("\\\\.\\") != 0 && dev.find("COM") == 0)
		dev = "\\\\.\\" + dev;

	HANDLE h = CreateFileA(dev.c_str(), GENERIC_READ | GENERIC_WRITE,
		0, NULL, OPEN_EXISTING, 0, NULL);
	if (h == INVALID_HANDLE_VALUE) {
		DWORD err = GetLastError();
		std::string hint;
		if (err == ERROR_FILE_NOT_FOUND)
			hint = " (device not found — is the board connected?)";
		else if (err == ERROR_ACCESS_DENIED)
			hint = " (access denied — another process may be using "
			       "this port)";
		throw std::runtime_error("Cannot open serial port " + port +
		                         " (error " + std::to_string(err) +
		                         ")" + hint);
	}

	/* Configure 115200 8N1, no flow control */
	DCB dcb;
	memset(&dcb, 0, sizeof(dcb));
	dcb.DCBlength = sizeof(dcb);
	if (!GetCommState(h, &dcb)) {
		CloseHandle(h);
		throw std::runtime_error("GetCommState failed");
	}
	dcb.BaudRate = CBR_115200;
	dcb.ByteSize = 8;
	dcb.Parity = NOPARITY;
	dcb.StopBits = ONESTOPBIT;
	dcb.fBinary = TRUE;
	dcb.fOutxCtsFlow = FALSE;
	dcb.fOutxDsrFlow = FALSE;
	dcb.fDtrControl = DTR_CONTROL_DISABLE;
	dcb.fRtsControl = RTS_CONTROL_DISABLE;
	dcb.fOutX = FALSE;
	dcb.fInX = FALSE;
	if (!SetCommState(h, &dcb)) {
		CloseHandle(h);
		throw std::runtime_error("SetCommState failed");
	}

	/* Set timeouts: reads return immediately with whatever is available */
	COMMTIMEOUTS timeouts;
	memset(&timeouts, 0, sizeof(timeouts));
	timeouts.ReadIntervalTimeout = MAXDWORD;
	timeouts.ReadTotalTimeoutMultiplier = 0;
	timeouts.ReadTotalTimeoutConstant = 0;
	timeouts.WriteTotalTimeoutMultiplier = 0;
	timeouts.WriteTotalTimeoutConstant = 5000;
	SetCommTimeouts(h, &timeouts);

	PurgeComm(h, PURGE_RXCLEAR | PURGE_TXCLEAR);

	_serial_handle = h;
}

void TTMicropython::closeSerial()
{
	if (_serial_handle != INVALID_HANDLE_VALUE) {
		CloseHandle(_serial_handle);
		_serial_handle = INVALID_HANDLE_VALUE;
	}
}

int TTMicropython::serialWrite(const uint8_t *data, size_t len)
{
	DWORD written = 0;
	if (!WriteFile(_serial_handle, data, static_cast<DWORD>(len),
	               &written, NULL))
		return -1;
	return static_cast<int>(written);
}

int TTMicropython::serialRead(uint8_t *buf, size_t maxlen,
                              int timeout_ms)
{
	/* Set read timeout for this call */
	COMMTIMEOUTS timeouts;
	memset(&timeouts, 0, sizeof(timeouts));
	timeouts.ReadIntervalTimeout = MAXDWORD;
	timeouts.ReadTotalTimeoutMultiplier = MAXDWORD;
	timeouts.ReadTotalTimeoutConstant = timeout_ms;
	SetCommTimeouts(_serial_handle, &timeouts);

	DWORD bytes_read = 0;
	if (!ReadFile(_serial_handle, buf, static_cast<DWORD>(maxlen),
	              &bytes_read, NULL))
		return -1;
	return static_cast<int>(bytes_read);
}

#else /* POSIX (Linux + macOS) */

void TTMicropython::openSerial(const std::string &port)
{
	int fd = open(port.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK);
	if (fd < 0) {
		std::string hint;
		if (errno == EACCES)
			hint = " (permission denied — try running as root "
			       "or add user to 'dialout' group)";
		else if (errno == EBUSY)
			hint = " (device busy — another process may be using "
			       "this port, e.g. mpremote or minicom)";
		else if (errno == ENOENT)
			hint = " (device not found — is the board connected?)";
		throw std::runtime_error("Cannot open serial port " + port +
		                         ": " + strerror(errno) + hint);
	}

	/* Clear O_NONBLOCK after open — we use select() for timeouts */
	int flags = fcntl(fd, F_GETFL, 0);
	fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);

	struct termios tty;
	memset(&tty, 0, sizeof(tty));
	if (tcgetattr(fd, &tty) != 0) {
		close(fd);
		throw std::runtime_error("tcgetattr failed: " +
		                         std::string(strerror(errno)));
	}

	cfsetospeed(&tty, B115200);
	cfsetispeed(&tty, B115200);

	/* 8N1, no flow control */
	tty.c_cflag &= ~PARENB;
	tty.c_cflag &= ~CSTOPB;
	tty.c_cflag &= ~CSIZE;
	tty.c_cflag |= CS8;
	tty.c_cflag &= ~CRTSCTS;
	tty.c_cflag |= CLOCAL | CREAD;

	/* Raw mode */
	tty.c_iflag &= ~(IXON | IXOFF | IXANY);
	tty.c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP |
	                  INLCR | IGNCR | ICRNL);
	tty.c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
	tty.c_oflag &= ~OPOST;

	tty.c_cc[VMIN] = 0;
	tty.c_cc[VTIME] = 1;  /* 100ms inter-char timeout */

	if (tcsetattr(fd, TCSANOW, &tty) != 0) {
		close(fd);
		throw std::runtime_error("tcsetattr failed: " +
		                         std::string(strerror(errno)));
	}

	tcflush(fd, TCIOFLUSH);

	_fd = fd;
}

void TTMicropython::closeSerial()
{
	if (_fd >= 0) {
		close(_fd);
		_fd = -1;
	}
}

int TTMicropython::serialWrite(const uint8_t *data, size_t len)
{
	size_t written = 0;
	while (written < len) {
		ssize_t n = write(_fd, data + written, len - written);
		if (n < 0) {
			if (errno == EINTR) continue;
			return -1;
		}
		written += n;
	}
	return static_cast<int>(written);
}

int TTMicropython::serialRead(uint8_t *buf, size_t maxlen,
                              int timeout_ms)
{
	fd_set rfds;
	struct timeval tv;
	FD_ZERO(&rfds);
	FD_SET(_fd, &rfds);
	tv.tv_sec = timeout_ms / 1000;
	tv.tv_usec = (timeout_ms % 1000) * 1000;

	int ret = select(_fd + 1, &rfds, NULL, NULL, &tv);
	if (ret < 0 && errno != EINTR) return -1;
	if (ret <= 0) return 0;  /* timeout or EINTR */

	ssize_t n;
	do {
		n = read(_fd, buf, maxlen);
	} while (n < 0 && errno == EINTR);
	return static_cast<int>(n);
}

#endif /* _WIN32 */

void TTMicropython::drainSerial()
{
	uint8_t buf[256];
	while (serialRead(buf, sizeof(buf), 100) > 0) {
		/* discard */
	}
}

/* ═══════════════════════════════════════════════════════════════════════════
 *  MicroPython raw REPL protocol
 * ═══════════════════════════════════════════════════════════════════════════ */

bool TTMicropython::enterRawRepl()
{
	if (_in_raw_repl) return true;

	/* Try up to 3 times to enter raw REPL.
	 * The board may be in various states: running a program, at the
	 * friendly REPL, in paste mode, or even in a crashed state.
	 */
	for (int retry = 0; retry < 3; retry++) {
		if (retry > 0) {
			if (_verbose > 0)
				printInfo("Retrying raw REPL entry (attempt " +
				          std::to_string(retry + 1) + "/3)...");
			sleep_ms(500);  /* 500ms between retries */
		}

		/* Interrupt any running program: Ctrl-C twice */
		interrupt();

		/* Enter raw REPL: Ctrl-A */
		const uint8_t ctrl_a = 0x01;
		serialWrite(&ctrl_a, 1);

		/* Wait for prompt: "raw REPL; CTRL-B to exit\r\n>" */
		std::string response;
		uint8_t buf[256];
		int attempts = 0;
		while (attempts < 50) {  /* up to 5 seconds */
			int n = serialRead(buf, sizeof(buf), 100);
			if (n > 0) {
				response.append(reinterpret_cast<char *>(buf),
				                n);
				size_t rp = response.find("raw REPL");
				if (rp != std::string::npos &&
				    response.find('>', rp) !=
				    std::string::npos) {
					_in_raw_repl = true;
					if (_verbose > 0)
						printInfo("Entered MicroPython "
						          "raw REPL");
					return true;
				}
			}
			attempts++;
		}

		if (_verbose > 0)
			printInfo("Raw REPL not detected, response: " +
			          response.substr(0, 100));
	}

	printError("Failed to enter MicroPython raw REPL after 3 attempts");
	return false;
}

void TTMicropython::exitRawRepl()
{
	if (!_in_raw_repl) return;

	/* Exit raw REPL: Ctrl-B */
	const uint8_t ctrl_b = 0x02;
	serialWrite(&ctrl_b, 1);
	sleep_ms(100);
	drainSerial();
	_in_raw_repl = false;

	if (_verbose > 0)
		printInfo("Exited MicroPython raw REPL");
}

TTMicropython::ReplResult TTMicropython::execRaw(const std::string &code,
                                                 int timeout_ms)
{
	ReplResult result;
	result.ok = false;

	if (!_in_raw_repl) {
		result.err = "Not in raw REPL mode";
		return result;
	}

	/* Send code + Ctrl-D to execute */
	serialWrite(reinterpret_cast<const uint8_t *>(code.c_str()),
	            code.size());
	const uint8_t ctrl_d = 0x04;
	serialWrite(&ctrl_d, 1);

	/* Read response: OK<stdout>\x04<stderr>\x04> */
	std::string raw;
	uint8_t buf[1024];
	int elapsed = 0;
	const int poll_ms = 50;

	while (elapsed < timeout_ms) {
		int n = serialRead(buf, sizeof(buf), poll_ms);
		if (n > 0) {
			raw.append(reinterpret_cast<char *>(buf), n);
			/* Check if we have the full response:
			 * "OK" + stdout + \x04 + stderr + \x04 + ">"
			 * We need at least 2 \x04 markers after "OK"
			 */
			size_t ok_pos = raw.find("OK");
			if (ok_pos != std::string::npos) {
				/* Count \x04 markers after OK */
				int markers = 0;
				size_t last_marker = std::string::npos;
				for (size_t i = ok_pos + 2; i < raw.size(); i++) {
					if (raw[i] == 0x04) {
						markers++;
						if (markers == 1)
							last_marker = i;
						else if (markers == 2) {
							last_marker = i;
							break;
						}
					}
				}
				if (markers >= 2 && last_marker + 1 < raw.size()) {
					/* Parse: OK<stdout>\x04<stderr>\x04> */
					size_t stdout_start = ok_pos + 2;
					size_t first_marker = raw.find('\x04',
					                               stdout_start);
					result.out = raw.substr(stdout_start,
					                        first_marker - stdout_start);
					size_t stderr_start = first_marker + 1;
					result.err = raw.substr(stderr_start,
					                        last_marker - stderr_start);
					result.ok = result.err.empty();
					return result;
				}
			}
		}
		elapsed += poll_ms;
	}

	result.err = "Timeout waiting for raw REPL response";
	if (_verbose > 0 && !raw.empty())
		printError("Partial response: " + raw);
	return result;
}

/* ═══════════════════════════════════════════════════════════════════════════
 *  SRAM Programming
 * ═══════════════════════════════════════════════════════════════════════════ */

bool TTMicropython::setupSramProgramming()
{
	/* Setup script: the iCE40 SPI slave configuration entry of Lattice
	 * TN-02001 (iCE40 Programming and Configuration), on the TTDBv3
	 * pins: sck GPIO6, mosi GPIO3, ss GPIO5, CRESET_B GPIO1. The first
	 * two are pins of the RP2350's SPI0, which sends everything at 2 MHz
	 * (the iCE40 asks for 1 to 25 MHz). It is set up first, so that a
	 * failure there leaves the running design alone. The sequence and
	 * waits are:
	 * 1. Drive CRESET_B and SS low, wait 15 ms (the datasheet asks for
	 *    >= 200 ns)
	 * 2. Release CRESET_B, wait 15 ms (the iCE40 needs >= 1200 us to
	 *    clear its configuration memory)
	 * 3. Drive SS high, wait 2 ms, send 8 clocks on SCK
	 * 4. Drive SS low, wait 2 ms; the bitstream follows (CPOL=0, CPHA=0,
	 *    MSB first, SS stays low)
	 * After the bitstream, finalizeSramProgramming() sends 104 clocks
	 * (the datasheet asks for >= 49), releases SS and sends 16 more.
	 */
	std::string setup = R"(
from machine import Pin, SPI
import time

# TTDBv3 SPI programming pins, used directly:
#   sck=6 (MNG03), mosi=3 (MNG00), ss=5 (MNG02), reset=1 (CTRL_SEL_nRST)
# No miso: SPI0's default for it is GPIO16, the project clock.
spi = SPI(0, 2_000_000, sck=Pin(6), mosi=Pin(3), miso=None)
ss = Pin(5, Pin.OUT, value=1)
reset = Pin(1, Pin.OUT, value=1)

# iCE40 SPI slave config entry:
# CRESET low, SS low
reset.value(0)
ss.value(0)
time.sleep_ms(15)
# Release CRESET
reset.value(1)
time.sleep_ms(15)

# 8 dummy clocks with SS high (TN-02001)
ss.value(1)
time.sleep_ms(2)
spi.write(bytes(1))
# Pull SS low for bitstream transfer
ss.value(0)
time.sleep_ms(2)
print("SETUP_OK")
)";

	ReplResult r = execRaw(setup, 5000);
	if (!r.ok || r.out.find("SETUP_OK") == std::string::npos) {
		printError("SRAM setup failed");
		if (!r.err.empty())
			printError("Error: " + r.err);
		if (_verbose > 0 && !r.out.empty())
			printInfo("Output: " + r.out);
		return false;
	}

	if (_verbose > 0)
		printInfo("SRAM programming setup complete");
	return true;
}

bool TTMicropython::waitFor(const std::string &what, std::string &raw,
                            int timeout_ms)
{
	const auto deadline = std::chrono::steady_clock::now() +
	                      std::chrono::milliseconds(timeout_ms);
	uint8_t buf[256];
	while (what.empty() ? raw.empty() : raw.find(what) == std::string::npos) {
		if (std::chrono::steady_clock::now() >= deadline)
			return false;
		int n = serialRead(buf, sizeof(buf), 50);
		if (n < 0)
			return false;
		raw.append(reinterpret_cast<char *>(buf), n);
	}
	return true;
}

void TTMicropython::streamBitstream(const std::vector<uint8_t> &bitstream)
{
	/* One program reads the whole bitstream, so nothing is compiled per
	 * chunk, and SPI0 shifts each chunk out. The chunks are base64 so
	 * that they never hold a Ctrl-C: the board can still be interrupted
	 * if this end goes away half way. The board answers '#' once it has
	 * passed a chunk on, and only then is the next one sent.
	 */
	const size_t chunk_size = 3072;  /* 4096 characters of base64 */
	const int timeout_ms = 5000;
	const size_t total = bitstream.size();
	const std::string code =
		"import sys\n"
		"from binascii import a2b_base64\n"
		"left = " + std::to_string(total) + "\n"
		"while left:\n"
		"    n = min(left, " + std::to_string(chunk_size) + ")\n"
		"    d = a2b_base64(sys.stdin.buffer.read((n + 2) // 3 * 4))\n"
		"    if len(d) != n:\n"
		"        raise ValueError('got %d bytes of %d' % (len(d), n))\n"
		"    spi.write(d)\n"
		"    left -= n\n"
		"    print('#', end='')\n"
		"\x04";

	std::string raw;
	if (serialWrite(reinterpret_cast<const uint8_t *>(code.data()), code.size()) < 0 ||
	    !waitFor("OK", raw, timeout_ms))
		throw std::runtime_error("the board did not start reading the bitstream");
	raw.erase(0, raw.find("OK") + 2);

	ProgressBar progress("Writing", total, 50, _verbose < 0);
	for (size_t sent = 0; sent < total;) {
		const size_t n = std::min(chunk_size, total - sent);
		const std::string b64 = base64_encode(bitstream.data() + sent, n);
		if (serialWrite(reinterpret_cast<const uint8_t *>(b64.data()), b64.size()) < 0)
			throw std::runtime_error("write to the board failed at offset " +
			                         std::to_string(sent));
		if (!waitFor("", raw, timeout_ms))
			throw std::runtime_error("no answer from the board at offset " +
			                         std::to_string(sent));
		if (raw[0] != '#') {
			/* The program ended early: \x04<error>\x04> */
			waitFor("\x04>", raw, timeout_ms);
			raw.erase(std::remove(raw.begin(), raw.end(), '\x04'), raw.end());
			if (!raw.empty() && raw.back() == '>')
				raw.pop_back();
			throw std::runtime_error("the board stopped at offset " +
			                         std::to_string(sent) + ": " + raw);
		}
		raw.erase(0, 1);
		sent += n;
		progress.display(sent);
	}
	progress.done();

	if (!waitFor("\x04>", raw, timeout_ms) || raw != "\x04\x04>")
		throw std::runtime_error("the board did not finish reading the bitstream: " + raw);
}

void TTMicropython::interrupt()
{
	const uint8_t ctrl_c[] = {0x03, 0x03};
	serialWrite(ctrl_c, 2);
	sleep_ms(100);
	drainSerial();
}

bool TTMicropython::finalizeSramProgramming()
{
	std::string code = R"(
# Send >= 49 dummy clocks after bitstream (we send 104)
spi.write(bytes(13))
# Release SS
ss.value(1)
# A few more clocks for good measure
spi.write(bytes(2))
print("DONE_OK")
)";

	ReplResult r = execRaw(code, 5000);
	if (!r.ok || r.out.find("DONE_OK") == std::string::npos) {
		printError("SRAM finalize failed");
		if (!r.err.empty())
			printError("Error: " + r.err);
		return false;
	}
	return true;
}

void TTMicropython::program_sram()
{
	printInfo("TT FPGA: SRAM programming via MicroPython raw REPL");

	/* Read bitstream file */
	std::ifstream file(_filename, std::ios::binary | std::ios::ate);
	if (!file.is_open())
		throw std::runtime_error("Cannot open bitstream file: " + _filename);

	std::streamsize size = file.tellg();
	if (size < 1)
		throw std::runtime_error("Bitstream file is empty or unreadable: " +
		                         _filename);
	file.seekg(0, std::ios::beg);
	std::vector<uint8_t> bitstream(size);
	if (!file.read(reinterpret_cast<char *>(bitstream.data()), size))
		throw std::runtime_error("Failed to read bitstream file: " + _filename);
	file.close();

	printInfo("Bitstream: " + _filename + " (" +
	          std::to_string(size) + " bytes)");

	/* Open serial and enter raw REPL */
	openSerial(_serial_port);
	if (!enterRawRepl())
		throw std::runtime_error("Failed to enter raw REPL on " +
		                         _serial_port);

	/* Setup SRAM programming (reset FPGA, init SPI) */
	if (!setupSramProgramming())
		throw std::runtime_error("SRAM programming setup failed");

	/* If the transfer fails, we must still finalize (release SS, send
	 * dummy clocks) so the iCE40 isn't left in configuration mode.
	 */
	std::string sram_err;
	try {
		streamBitstream(bitstream);
	} catch (std::exception &e) {
		std::cout << std::endl;  /* leave the progress bar's line */
		sram_err = e.what();
		interrupt();
	}

	/* Always finalize: dummy clocks, release SS */
	bool finalized = finalizeSramProgramming();

	if (!sram_err.empty())
		throw std::runtime_error(sram_err);
	if (!finalized)
		throw std::runtime_error("SRAM finalize failed: the trailing clocks "
		                         "or the SS release did not complete");

	/* Post-programming: leave the board as a TTDBv3 design needs it.
	 * - The project clock on GPIO16 at 50 MHz: the TTDBv3's rp_projclk.
	 *   GPIO0 is the TT04 map's (the SDK loads GPIOMapTT04 on every
	 *   board). The rate is fixed at 50 MHz
	 *   (a design loaded this way must expect it) and read back once set.
	 * - CRESET (GPIO1) released with a pull-up.
	 * - The SPI programming pins (sck 6, mosi 3, ss 5) and the TT
	 *   interface pins (ui_in, uo_out, uio: GPIO17-40 on the RP2350B) to
	 *   high-impedance inputs, so nothing contends with the design or the
	 *   PMOD HAT. The management pins are left as the SDK set them.
	 * Any step that fails is an error: the board is not as asked.
	 */
	if (_verbose > 0)
		printInfo("Configuring post-programming board state...");

	ReplResult post = execRaw(R"(
from machine import Pin, PWM, mem32, freq
import time

# RP2350 PADS_BANK0: clear the pull-up (bit 3) and pull-down (bit 2) for a
# true high-impedance input.
PADS_BANK0 = 0x40038000

def set_hiz(gpio):
    Pin(gpio, Pin.IN)
    addr = PADS_BANK0 + 0x04 + gpio * 4
    mem32[addr] = mem32[addr] & ~(0x0C)

# The project clock: GPIO16, 50 MHz, from a 150 MHz system clock. The PWM is
# made twice: the first setup of an RP2350 PWM slice may not take.
freq(150_000_000)
clk = PWM(Pin(16))
clk.freq(50_000_000)
clk.duty_u16(32768)
clk.deinit()
time.sleep_ms(1)
clk = PWM(Pin(16))
clk.freq(50_000_000)
clk.duty_u16(32768)
if clk.freq() != 50_000_000:
    raise ValueError("the project clock on GPIO16 is %d Hz, not 50000000" % clk.freq())
print("CLK_OK", clk.freq())

Pin(1, Pin.OUT, value=1)
time.sleep_ms(1)
Pin(1, Pin.IN, Pin.PULL_UP)

for gpio in [3, 5, 6] + list(range(17, 41)):
    set_hiz(gpio)
print("POST_OK")
)", 5000);
	if (!post.ok || post.out.find("POST_OK") == std::string::npos) {
		exitRawRepl();
		closeSerial();
		throw std::runtime_error("post-programming board setup failed (clock on GPIO16, "
		                         "CRESET release, pins to high-impedance): " +
		                         (post.err.empty() ? post.out : post.err));
	}
	if (_verbose > 0)
		printInfo("Post-programming: " + post.out);

	exitRawRepl();
	closeSerial();

	printSuccess("SRAM programming complete");
}

/* ═══════════════════════════════════════════════════════════════════════════
 *  Flash Programming
 * ═══════════════════════════════════════════════════════════════════════════ */

void TTMicropython::program_flash()
{
	/* The TTDBv3 FPGA breakout board has no SPI flash chip.
	 * The iCE40UP5K has dedicated SPI pins (IOB_32a-35b) that connect
	 * via the FSPI bus to the pin header, but no flash is populated on
	 * either the FPGA breakout board or the demo PCB.
	 * Only SRAM programming is supported.
	 */
	throw std::runtime_error(
		"Flash programming is not supported on the TT FPGA Demo Board. "
		"The board has no SPI flash chip — only volatile SRAM "
		"programming (--write-sram) is available.");
}

/* ═══════════════════════════════════════════════════════════════════════════
 *  Detect
 * ═══════════════════════════════════════════════════════════════════════════ */

void TTMicropython::detect()
{
	printInfo("TT FPGA: Detecting board via MicroPython raw REPL");
	printInfo("Serial port: " + _serial_port);

	openSerial(_serial_port);
	if (!enterRawRepl())
		throw std::runtime_error("Failed to enter raw REPL on " +
		                         _serial_port);

	/* Query board info */
	std::string code = R"(
import sys
print("PLATFORM:" + sys.platform)
print("VERSION:" + sys.version)
try:
    import ttboard
    print("TTBOARD:yes")
    try:
        print("TTBOARD_VER:" + ttboard.__version__)
    except AttributeError:
        print("TTBOARD_VER:unknown")
except ImportError:
    print("TTBOARD:no")
try:
    from ttboard.demoboard import DemoBoard
    tt = DemoBoard.get()
    print("BOARD_VERSION:" + str(tt.version))
except Exception:
    pass
try:
    import machine
    uid = machine.unique_id()
    uid_hex = ''.join(['%02x' % b for b in uid])
    print("UID:" + uid_hex)
except Exception:
    pass
print("DETECT_OK")
)";

	ReplResult r = execRaw(code, 5000);
	if (!r.ok || r.out.find("DETECT_OK") == std::string::npos) {
		std::string why = r.err.empty() ? r.out : r.err;
		exitRawRepl();
		closeSerial();
		throw std::runtime_error("Board detection failed: " + why);
	}

	/* Parse and display results */
	std::istringstream iss(r.out);
	std::string line;
	while (std::getline(iss, line)) {
		/* Trim \r */
		if (!line.empty() && line.back() == '\r')
			line.pop_back();

		if (line.find("PLATFORM:") == 0)
			printInfo("Platform: " + line.substr(9));
		else if (line.find("VERSION:") == 0)
			printInfo("MicroPython: " + line.substr(8));
		else if (line.find("TTBOARD:yes") == 0)
			printInfo("TinyTapeout SDK: present");
		else if (line.find("TTBOARD:no") == 0)
			printInfo("TinyTapeout SDK: not found");
		else if (line.find("TTBOARD_VER:") == 0)
			printInfo("TinyTapeout SDK version: " + line.substr(12));
		else if (line.find("BOARD_VERSION:") == 0) {
			std::string ver = line.substr(14);
			printInfo("Board version: " + ver);
			if (ver.find("ttdbv3") == std::string::npos &&
			    ver.find("fpga") == std::string::npos)
				printWarn("This appears to be a TT ASIC board, "
				          "not an FPGA Demo Board. "
				          "FPGA programming is not possible.");
		} else if (line.find("UID:") == 0)
			printInfo("Board UID: " + line.substr(4));
	}

	exitRawRepl();
	closeSerial();
}

/* ═══════════════════════════════════════════════════════════════════════════
 *  Auto-detection – platform-specific USB VID/PID scanning
 * ═══════════════════════════════════════════════════════════════════════════ */

/* Target VID/PID: Raspberry Pi MicroPython
 * VID=0x2E8A, PID=0x0005 (RP2040) or PID=0x0011 (RP2350)
 */
static bool isTTMicropythonVidPid(uint16_t vid, uint16_t pid)
{
	return vid == 0x2E8A && (pid == 0x0005 || pid == 0x0011);
}

#if defined(_WIN32) || defined(_WIN64)

/* ── Windows: enumerate COM ports via SetupDi ── */
std::string TTMicropython::detectSerialPort(int8_t verbose)
{
	std::vector<std::string> candidates;

	HDEVINFO devInfo = SetupDiGetClassDevs(&GUID_DEVINTERFACE_COMPORT,
		NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
	if (devInfo == INVALID_HANDLE_VALUE) {
		printError("No TinyTapeout board found (SetupDi enumeration "
		           "failed)");
		return "";
	}

	SP_DEVINFO_DATA devInfoData;
	devInfoData.cbSize = sizeof(devInfoData);

	for (DWORD i = 0; SetupDiEnumDeviceInfo(devInfo, i, &devInfoData);
	     i++) {
		/* Get hardware ID to extract VID/PID */
		char hwId[256] = {0};
		if (!SetupDiGetDeviceRegistryPropertyA(devInfo, &devInfoData,
		    SPDRP_HARDWAREID, NULL, (BYTE *)hwId, sizeof(hwId),
		    NULL))
			continue;

		/* Parse VID/PID from hardware ID string like
		 * "USB\\VID_2E8A&PID_0005&..." */
		std::string hwIdStr(hwId);
		uint16_t vid = 0, pid = 0;
		size_t vpos = hwIdStr.find("VID_");
		size_t ppos = hwIdStr.find("PID_");
		if (vpos != std::string::npos)
			vid = static_cast<uint16_t>(
				strtoul(hwIdStr.c_str() + vpos + 4, NULL, 16));
		if (ppos != std::string::npos)
			pid = static_cast<uint16_t>(
				strtoul(hwIdStr.c_str() + ppos + 4, NULL, 16));

		if (!isTTMicropythonVidPid(vid, pid))
			continue;

		/* Get COM port name from registry */
		HKEY key = SetupDiOpenDevRegKey(devInfo, &devInfoData,
			DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
		if (key == INVALID_HANDLE_VALUE)
			continue;

		char portName[64] = {0};
		DWORD portNameLen = sizeof(portName);
		DWORD type = 0;
		if (RegQueryValueExA(key, "PortName", NULL, &type,
		    (BYTE *)portName, &portNameLen) == ERROR_SUCCESS) {
			if (verbose > 0)
				printInfo(std::string(portName) +
				          ": VID=" + std::to_string(vid) +
				          " PID=" + std::to_string(pid));
			candidates.push_back(std::string(portName));
		}
		RegCloseKey(key);
	}

	SetupDiDestroyDeviceInfoList(devInfo);

	if (candidates.empty()) {
		printError("No TinyTapeout board found (no RP2040/RP2350 "
		           "MicroPython COM port detected)");
		return "";
	}

	/* Sort for deterministic selection */
	std::sort(candidates.begin(), candidates.end());

	if (candidates.size() > 1) {
		printWarn("Multiple candidate devices found:");
		for (const auto &c : candidates)
			printWarn("  " + c);
		printWarn("Using first: " + candidates[0]);
		printWarn("Use -d to specify device explicitly");
	}

	if (verbose >= 0)
		printInfo("Auto-detected TT FPGA board on " + candidates[0]);

	return candidates[0];
}

#elif defined(__APPLE__)

/* ── macOS: scan /dev/cu.usbmodem* ── */
std::string TTMicropython::detectSerialPort(int8_t verbose)
{
	/* On macOS, RP2040/RP2350 MicroPython devices appear as
	 * /dev/cu.usbmodemXXXX. The VID/PID is not read (that needs
	 * IOKit), so every /dev/cu.usbmodem* device is a candidate: with
	 * more than one, the first in sorted order is used and -d selects
	 * another.
	 */
	std::vector<std::string> candidates;

	DIR *dir = opendir("/dev");
	if (!dir) {
		printError("No TinyTapeout board found (cannot scan /dev)");
		return "";
	}

	struct dirent *entry;
	while ((entry = readdir(dir)) != NULL) {
		std::string name(entry->d_name);
		if (name.find("cu.usbmodem") == 0) {
			std::string dev = "/dev/" + name;
			if (verbose > 0)
				printInfo("Found USB modem device: " + dev);
			candidates.push_back(dev);
		}
	}
	closedir(dir);

	if (candidates.empty()) {
		printError("No TinyTapeout board found (no /dev/cu.usbmodem* "
		           "device detected)");
		return "";
	}

	/* Sort for deterministic selection */
	std::sort(candidates.begin(), candidates.end());

	if (candidates.size() > 1) {
		printWarn("Multiple /dev/cu.usbmodem* devices found "
		          "(the USB VID/PID is not checked on macOS):");
		for (const auto &c : candidates)
			printWarn("  " + c);
		printWarn("Using first: " + candidates[0]);
		printWarn("Use -d to specify device explicitly");
	}

	if (verbose >= 0)
		printInfo("Auto-detected TT FPGA board on " + candidates[0]);

	return candidates[0];
}

#else

/* ── Linux: scan /dev/ttyACM* + sysfs VID/PID ── */
std::string TTMicropython::detectSerialPort(int8_t verbose)
{
	std::vector<std::string> candidates;

	DIR *dir = opendir("/sys/class/tty");
	if (!dir) {
		printError("No TinyTapeout board found (cannot scan "
		           "/sys/class/tty)");
		return "";
	}

	struct dirent *entry;
	while ((entry = readdir(dir)) != NULL) {
		std::string name(entry->d_name);
		if (name.find("ttyACM") != 0)
			continue;

		std::string dev = "/dev/" + name;
		if (access(dev.c_str(), F_OK) != 0)
			continue;

		/* Read VID/PID from sysfs */
		std::string sysfs_base = "/sys/class/tty/" + name +
		                         "/device/..";
		std::ifstream vid_file(sysfs_base + "/idVendor");
		std::ifstream pid_file(sysfs_base + "/idProduct");

		if (!vid_file.is_open() || !pid_file.is_open())
			continue;

		std::string vid_str, pid_str;
		std::getline(vid_file, vid_str);
		std::getline(pid_file, pid_str);

		uint16_t vid = static_cast<uint16_t>(
			strtoul(vid_str.c_str(), NULL, 16));
		uint16_t pid = static_cast<uint16_t>(
			strtoul(pid_str.c_str(), NULL, 16));

		if (verbose > 0)
			printInfo(name + ": VID=" + vid_str +
			          " PID=" + pid_str);

		if (isTTMicropythonVidPid(vid, pid))
			candidates.push_back(dev);
	}
	closedir(dir);

	if (candidates.empty()) {
		printError("No TinyTapeout board found (no RP2040/RP2350 "
		           "MicroPython device on /dev/ttyACM*)");
		return "";
	}

	/* Sort for deterministic selection */
	std::sort(candidates.begin(), candidates.end());

	if (candidates.size() > 1) {
		printWarn("Multiple candidate devices found:");
		for (const auto &c : candidates)
			printWarn("  " + c);
		printWarn("Using first: " + candidates[0]);
		printWarn("Use -d to specify device explicitly");
	}

	if (verbose >= 0)
		printInfo("Auto-detected TT FPGA board on " + candidates[0]);

	return candidates[0];
}

#endif /* platform detection */
