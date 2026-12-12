// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2025 Tim Ansell <me@mith.ro>
 *
 * TinyTapeout FPGA Demo Board support via MicroPython raw REPL.
 * Programs the iCE40UP5K FPGA through the RP2350B running MicroPython.
 */

#ifndef SRC_TTMICROPYTHON_HPP_
#define SRC_TTMICROPYTHON_HPP_

#include <cstdint>
#include <string>
#include <vector>

#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
#endif

class TTMicropython {
 public:
	TTMicropython(const std::string &filename, const std::string &file_type,
	              const std::string &serial_port, bool write_flash,
	              bool verify, int8_t verbose);
	~TTMicropython();

	/* Auto-detect a TT FPGA Demo Board serial port.
	 * Linux: scans /dev/ttyACM* + sysfs VID/PID
	 * macOS: scans /dev/cu.usbmodem*, no VID/PID check (-d selects one
	 *        when there is more than one)
	 * Windows: enumerates COM ports via SetupDi + registry VID/PID
	 */
	static std::string detectSerialPort(int8_t verbose);

	void program_sram();     /* iCE40 CRAM load via SPI */
	void program_flash();    /* Not supported: no flash on TTDBv3 */
	void detect();           /* Probe board, print info */

 private:
	/* Serial port (platform-abstracted) */
	void openSerial(const std::string &port);
	void closeSerial();
	int serialWrite(const uint8_t *data, size_t len);
	int serialRead(uint8_t *buf, size_t maxlen, int timeout_ms);
	void drainSerial();
	/* Append to raw until it holds what, or anything at all if what is empty */
	bool waitFor(const std::string &what, std::string &raw, int timeout_ms);
	void interrupt();        /* Ctrl-C: stop what the board runs */

	/* MicroPython raw REPL protocol */
	bool enterRawRepl();
	void exitRawRepl();
	struct ReplResult {
		std::string out;
		std::string err;
		bool ok;
	};
	ReplResult execRaw(const std::string &code, int timeout_ms = 10000);

	/* iCE40 SRAM programming via SPI */
	bool setupSramProgramming();
	void streamBitstream(const std::vector<uint8_t> &bitstream);
	bool finalizeSramProgramming();

#if defined(_WIN32) || defined(_WIN64)
	HANDLE _serial_handle;
#else
	int _fd;
#endif
	std::string _filename;
	std::string _file_type;
	std::string _serial_port;
	bool _write_flash;
	bool _verify;
	int8_t _verbose;
	bool _in_raw_repl;
};

#endif  // SRC_TTMICROPYTHON_HPP_
