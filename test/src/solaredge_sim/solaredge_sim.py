#!/usr/bin/env python3
"""
Minimal SolarEdge SunSpec simulator, for testing limiter (re)detection in
dbus-fronius.

It serves the SunSpec common model (manufacturer "SolarEdge"), a model 103
three phase inverter and the SolarEdge-specific EDPC registers at 0xF300.
How reads of the maximum power register (0xF304) and writes to the EDPC
registers are answered can be changed while running, to mimic the transient
errors seen on real SolarEdge inverters.

Requires pymodbus 3.16 (uses the SimDevice API):
    python3 -m venv venv && ./venv/bin/pip install pymodbus==3.16.2

Configure dbus-fronius to find it (session bus, with localsettings running):
    dbus -y com.victronenergy.settings /Settings/Fronius/IPAddresses SetValue 127.0.0.1
    dbus -y com.victronenergy.settings /Settings/Fronius/ModbusAlternates SetValue 1502:1

Commands on stdin while running:
    f304 ok|timeout|busy|illegal   how to answer reads of 0xF304
    writes ok|timeout|busy         how to answer writes to the EDPC registers
    status                         show current modes and EDPC registers
"""

import argparse
import asyncio
import logging
import os
import struct
import sys
import time

from pymodbus.constants import ExcCodes
from pymodbus.server import ModbusTcpServer
from pymodbus.simulator import DataType, SimData, SimDevice

SUNSPEC_BASE = 40000
EDPC_FIRST = 0xF300
EDPC_LAST = 0xF323  # DynamicActivePowerLimit (0xF322) is a float32

# EDPC registers, see software/src/solaredge_limiter.cpp
EDPC_NAMES = {
	0xF300: ("EnableDynamicPowerControl", "u16"),
	0xF304: ("MaxActivePower", "f32"),
	0xF310: ("CommandTimeout", "u32"),
	0xF312: ("FallbackActivePowerLimit", "f32"),
	0xF318: ("ActivePowerRampUpRate", "f32"),
	0xF31A: ("ActivePowerRampDownRate", "f32"),
	0xF322: ("DynamicActivePowerLimit", "f32"),
}

FAIL_MODES = {
	"ok": None,
	"timeout": "timeout",
	"busy": ExcCodes.DEVICE_BUSY,
	"illegal": ExcCodes.ILLEGAL_ADDRESS,
}

# Longer than the 5 second timeout used by dbus-fronius, so the client gives
# up. It drops the late answer because the transaction id is no longer pending.
STALL_SECONDS = 8


def log(msg):
	print(time.strftime("%H:%M:%S"), msg, flush=True)


def string_regs(s, count):
	b = s.encode("ascii").ljust(count * 2, b"\0")[:count * 2]
	return list(struct.unpack(">%dH" % count, b))


def f32_regs(value):
	# dbus-fronius memcpy's the register array into a float, so on a little
	# endian host the low word comes first.
	return list(struct.unpack("<2H", struct.pack("<f", value)))


def regs_f32(regs):
	return struct.unpack("<f", struct.pack("<2H", *regs))[0]


def regs_u32(regs):
	return struct.unpack("<I", struct.pack("<2H", *regs))[0]


def s16(v):
	return v & 0xFFFF


class Simulator:
	def __init__(self, args):
		self.args = args
		self.f304_mode = args.f304
		self.write_mode = "ok"
		self.fail_first = args.fail_first
		self.f304_reads = 0
		self.image = {}
		self.build_image()

	def build_image(self):
		a = self.args
		regs = string_regs("SunS", 2)

		# Common model (1), 66 registers
		common = (string_regs("SolarEdge", 16) + string_regs("SE%dK-SIM" % (a.max_power // 1000), 16) +
			string_regs("", 8) + string_regs("0004.0020.0000", 8) + string_regs(a.serial, 16) + [1, 0])
		regs += [1, len(common)] + common

		# Three phase inverter, integer + scale factor (103), 50 registers
		inv = [0] * 50
		power = a.power
		current = power / 230.0 / 3
		inv[0] = int(current * 100)          # A, A_SF -2
		inv[1:4] = [int(current * 100)] * 3  # AphA..C
		inv[4] = s16(-2)                     # A_SF
		inv[5:8] = [4000] * 3                # PPVphAB.. (V_SF -1)
		inv[8:11] = [2300] * 3               # PhVphA..C
		inv[11] = s16(-1)                    # V_SF
		inv[12] = int(power)                 # W
		inv[13] = 0                          # W_SF
		inv[14] = 5000                       # Hz
		inv[15] = s16(-2)                    # Hz_SF
		energy = a.energy
		inv[22:24] = [energy >> 16, energy & 0xFFFF]  # WH (acc32, big endian)
		inv[24] = 0                          # WH_SF
		inv[36] = 4                          # St = MPPT
		regs += [103, len(inv)] + inv

		# End model
		regs += [0xFFFF, 0]

		for i, v in enumerate(regs):
			self.image[SUNSPEC_BASE + i] = v

		# EDPC defaults, as on a real inverter
		self.set_edpc(0xF300, [0])
		self.set_edpc(0xF304, f32_regs(a.max_power))
		self.set_edpc(0xF310, [60, 0])
		self.set_edpc(0xF312, f32_regs(100))
		self.set_edpc(0xF318, f32_regs(5))
		self.set_edpc(0xF31A, f32_regs(5))
		self.set_edpc(0xF322, f32_regs(100))

	def set_edpc(self, address, values):
		for i, v in enumerate(values):
			self.image[address + i] = v

	def describe(self, address):
		name, kind = EDPC_NAMES[address]
		if kind == "u16":
			value = self.image.get(address, 0)
		elif kind == "u32":
			value = regs_u32([self.image.get(address, 0), self.image.get(address + 1, 0)])
		else:
			value = round(regs_f32([self.image.get(address, 0), self.image.get(address + 1, 0)]), 2)
		return "%s=%s" % (name, value)

	async def fail(self, mode, what):
		if mode is None:
			return None
		if mode == "timeout":
			log("  -> not answering %s (stall %ds)" % (what, STALL_SECONDS))
			await asyncio.sleep(STALL_SECONDS)
			return ExcCodes.DEVICE_FAILURE  # Too late, the client gave up
		log("  -> answering %s with exception %s" % (what, mode.name))
		return mode

	async def action(self, function_code, start_address, address, count, registers, set_values):
		end = address + count
		edpc = address <= EDPC_LAST and end > EDPC_FIRST

		if set_values is None:
			# Read: serve from our register image
			if edpc and address <= 0xF305 and end > 0xF304:
				self.f304_reads += 1
				mode = self.f304_mode
				if self.fail_first > 0:
					self.fail_first -= 1
					mode = "timeout"
					log("Read MaxActivePower #%d (forced timeout, %d more to go)" % (self.f304_reads, self.fail_first))
				else:
					log("Read MaxActivePower #%d (mode %s)" % (self.f304_reads, mode))
				result = await self.fail(FAIL_MODES[mode], "read of 0xF304")
				if result is not None:
					return result
			for i in range(count):
				registers[address - start_address + i] = self.image.get(address + i, 0)
			return None

		# Write
		if not edpc:
			return ExcCodes.ILLEGAL_ADDRESS
		result = await self.fail(FAIL_MODES[self.write_mode], "write to 0x%04X" % address)
		if result is not None:
			return result
		self.set_edpc(address, list(set_values))
		if address in EDPC_NAMES:
			log("Write %s" % self.describe(address))
		else:
			log("Write 0x%04X %s" % (address, list(set_values)))
		return None

	def command(self, line):
		words = line.split()
		if not words:
			return
		if words[0] == "f304" and len(words) == 2 and words[1] in FAIL_MODES:
			self.f304_mode = words[1]
			self.fail_first = 0
			log("Reads of 0xF304: %s" % self.f304_mode)
		elif words[0] == "writes" and len(words) == 2 and words[1] in ("ok", "timeout", "busy"):
			self.write_mode = words[1]
			log("EDPC writes: %s" % self.write_mode)
		elif words[0] == "status":
			log("f304=%s (forced timeouts left: %d) writes=%s reads of 0xF304 so far: %d" % (
				self.f304_mode, self.fail_first, self.write_mode, self.f304_reads))
			for address in sorted(EDPC_NAMES):
				log("  " + self.describe(address))
		else:
			print("Commands: f304 ok|timeout|busy|illegal, writes ok|timeout|busy, status", flush=True)


async def main():
	parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
	parser.add_argument("--host", default="127.0.0.1")
	parser.add_argument("--port", type=int, default=1502)
	parser.add_argument("--unit", type=int, default=1, help="Modbus unit id (default 1)")
	parser.add_argument("--serial", default="7E123456", help="serial number")
	parser.add_argument("--max-power", type=int, default=10000, help="MaxActivePower in W")
	parser.add_argument("--power", type=int, default=3000, help="AC power in W")
	parser.add_argument("--energy", type=int, default=12345678, help="total energy in Wh")
	parser.add_argument("--f304", choices=FAIL_MODES, default="ok",
		help="initial mode for reads of 0xF304")
	parser.add_argument("--fail-first", type=int, default=1, metavar="N",
		help="let the first N reads of 0xF304 time out, then use --f304 mode (default 1)")
	parser.add_argument("--verbose", action="store_true", help="show pymodbus' own log output")
	args = parser.parse_args()

	# pymodbus logs deprecation warnings and frame dumps, hide them by default
	logging.basicConfig()
	logging.getLogger("pymodbus").setLevel(logging.DEBUG if args.verbose else logging.CRITICAL)

	sim = Simulator(args)
	device = SimDevice(
		id=args.unit,
		simdata=[SimData(SUNSPEC_BASE, count=EDPC_LAST + 1 - SUNSPEC_BASE, values=0,
			datatype=DataType.REGISTERS)],
		action=sim.action)
	server = ModbusTcpServer(device, address=(args.host, args.port))

	# Read stdin unbuffered: sys.stdin.readline() would keep extra lines in
	# Python's buffer, where add_reader doesn't see them.
	pending = b""
	def on_stdin():
		nonlocal pending
		data = os.read(sys.stdin.fileno(), 4096)
		if not data:
			loop.remove_reader(sys.stdin.fileno())
			return
		pending += data
		while b"\n" in pending:
			line, pending = pending.split(b"\n", 1)
			sim.command(line.decode(errors="replace"))

	loop = asyncio.get_running_loop()
	loop.add_reader(sys.stdin.fileno(), on_stdin)

	log("SolarEdge simulator on %s:%d unit %d, f304=%s, first %d read(s) of 0xF304 time out" % (
		args.host, args.port, args.unit, args.f304, args.fail_first))
	await server.serve_forever()


if __name__ == "__main__":
	try:
		asyncio.run(main())
	except KeyboardInterrupt:
		pass
