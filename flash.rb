#!/usr/bin/env ruby
# frozen_string_literal: true

# Build and flash the Q1 Max without the unplug + hold-Esc dance.
#
#   ./flash.rb              # build, reboot into DFU over raw HID, flash, wait for it back
#   ./flash.rb --no-build   # flash the existing .bin
#   ./flash.rb --dfu        # skip the remote reboot, wait for the hold-Esc dance
#   ./flash.rb --udev       # print a udev rule so the privileged steps stop needing sudo
#
# The remote reboot needs firmware that already carries the 0xAC bootloader
# command (keymap.c, raw_hid_receive_keychron). Firmware without it ignores the
# packet, so just run ./flash.rb anyway: it builds, tries the reboot, and when
# no DFU device turns up it asks for the bootloader by hand and waits. Nothing
# has to be unplugged before starting.
#
# The cable has to be in; the side slider does not have to be on Cable, since
# raw HID arrives over USB whatever transport is active.

require "optparse"

KEYBOARD = "keychron/q1_max/ansi_encoder"
KEYMAP   = "default"
ROOT     = __dir__
BIN      = File.join(ROOT, "keychron_q1_max_ansi_encoder_default.bin")

KB_VID        = "3434"
KB_PID        = "0810"
DFU_ID        = "0483:df11"
RAW_USAGE_PAGE = [0x06, 0x60, 0xFF].pack("C*") # Usage Page (Vendor 0xFF60)
# uevent spells it HID_ID=<bus>:<vid>:<pid>, zero-padded (0003:00003434:00000810)
HID_ID_RE     = /HID_ID=[0-9a-f]+:0*#{KB_VID}:0*#{KB_PID}$/i
BOOT_PACKET   = [0xAC, "K".ord, "B".ord].freeze
RAW_EPSIZE    = 32
TIMEOUT       = 20
REBOOT_WAIT   = 8   # DFU shows up almost at once after the command lands
MANUAL_WAIT   = 180 # waiting for a human to do the hold-Esc dance

UDEV_RULE = <<~RULE
  # Keychron Q1 Max: raw HID + DFU without sudo
  SUBSYSTEM=="hidraw", ATTRS{idVendor}=="#{KB_VID}", ATTRS{idProduct}=="#{KB_PID}", TAG+="uaccess"
  SUBSYSTEM=="usb", ATTR{idVendor}=="0483", ATTR{idProduct}=="df11", TAG+="uaccess"
RULE

options = { build: true, dfu: false }
OptionParser.new do |o|
  o.banner = "usage: ./flash.rb [--no-build] [--dfu] [--udev]"
  o.on("--no-build", "skip the build, flash the existing .bin") { options[:build] = false }
  o.on("--dfu", "skip the remote reboot, wait for you to enter DFU by hand") { options[:dfu] = true }
  o.on("--udev", "print a udev rule and exit") { puts UDEV_RULE; exit }
  o.on("-h", "--help") { puts o; exit }
end.parse!

def wait_until(timeout)
  deadline = Time.now + timeout
  loop do
    return true if yield
    return false if Time.now > deadline

    sleep 0.2
  end
end

def wait_for(what, timeout: TIMEOUT, &block)
  abort "timed out waiting for #{what}" unless wait_until(timeout, &block)
end

def usb_present?(id)
  `lsusb`.include?(id)
end

def dfu_present?
  usb_present?(DFU_ID)
end

def keyboard_present?
  usb_present?("#{KB_VID}:#{KB_PID}")
end

# The keyboard exposes several hidraw nodes; the raw HID one is the interface
# whose report descriptor declares the vendor usage page 0xFF60.
def raw_hid_path
  Dir["/sys/class/hidraw/hidraw*"].sort.find do |sys|
    uevent = File.join(sys, "device/uevent")
    next false unless File.readable?(uevent)
    next false unless File.read(uevent).match?(HID_ID_RE)

    descriptor = File.join(sys, "device/report_descriptor")
    File.readable?(descriptor) && File.binread(descriptor).include?(RAW_USAGE_PAGE)
  end&.then { |sys| "/dev/#{File.basename(sys)}" }
end

def write_raw(path, bytes)
  packet = bytes.pack("C*").ljust(RAW_EPSIZE, "\0")
  File.open(path, "wb") { |f| f.write(packet) }
rescue Errno::EACCES, Errno::EPERM
  warn "#{path} not writable, using sudo (see ./flash.rb --udev to avoid this)"
  IO.popen(["sudo", "dd", "of=#{path}", "bs=#{RAW_EPSIZE}", "count=1", "status=none"], "wb") { |io| io.write(packet) }
  abort "could not write to #{path}" unless $?.success?
end

def dfu_flash
  cmd = ["dfu-util", "-a", "0", "-d", DFU_ID, "-s", "0x08000000:leave", "-D", BIN]
  return if system(*cmd)

  warn "dfu-util failed, retrying with sudo (see ./flash.rb --udev to avoid this)"
  system("sudo", *cmd, exception: true)
end

if options[:build]
  Dir.chdir(ROOT) { system("make", "#{KEYBOARD}:#{KEYMAP}", exception: true) }
end
abort "#{BIN} missing, build first" unless File.exist?(BIN)

# Firmware without the 0xAC command just ignores the packet, so never give up
# on the board - ask for the bootloader by hand and keep waiting.
def manual_bootstrap(why)
  puts
  puts "#{why}. Put the board into its bootloader by hand:"
  puts "  1. slide the side switch to Cable"
  puts "  2. unplug the USB cable"
  puts "  3. hold Esc, plug the cable back in, keep holding ~3s, release"
  puts
  puts "waiting up to #{MANUAL_WAIT}s for #{DFU_ID} (Ctrl-C to give up)"
  wait_for("DFU device #{DFU_ID}", timeout: MANUAL_WAIT) { dfu_present? }
end

if dfu_present?
  puts "board is already in DFU"
elsif options[:dfu]
  manual_bootstrap("Asked to skip the remote reboot")
elsif !keyboard_present?
  manual_bootstrap("Keyboard is not on USB (is the cable in?)")
elsif (path = raw_hid_path).nil?
  manual_bootstrap("No raw HID interface for #{KB_VID}:#{KB_PID}")
else
  puts "rebooting into DFU via #{path}"
  write_raw(path, BOOT_PACKET)
  unless wait_until(REBOOT_WAIT) { dfu_present? }
    manual_bootstrap("No DFU device after #{REBOOT_WAIT}s - this firmware probably predates the 0xAC command")
  end
end

puts "flashing #{File.basename(BIN)} (#{File.size(BIN) / 1024} KiB)"
dfu_flash

wait_for("keyboard to come back") { keyboard_present? }
puts "done, Q1 Max is back on #{KB_VID}:#{KB_PID}"
