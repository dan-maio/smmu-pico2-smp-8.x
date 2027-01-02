# Read the self-test counters of a RISC-V root over the RISC-V Debug Module's
# system bus (no hart halted). env: VIDPID ("0x0416 0x5951"), PASS FAIL SKIP.
# The xPack OpenOCD rp2350.cfg cannot make the rv0 target: plain DAP + DM regs.
adapter driver cmsis-dap
cmsis-dap vid_pid {*}$::env(VIDPID)
if {[info exists ::env(QUIRK)]} { cmsis-dap quirk $::env(QUIRK) }
transport select swd
adapter speed 2000
swd newdap rp2350 cpu -expected-id 0x4c013477
dap create rp2350.dap -chain-position rp2350.cpu -adiv6
init
proc dm_w {r v} { rp2350.dap apreg 0xa000 0xd04 [expr {$r*4}]; rp2350.dap apreg 0xa000 0xd0c $v }
proc dm_r {r} { rp2350.dap apreg 0xa000 0xd04 [expr {$r*4}]; return [rp2350.dap apreg 0xa000 0xd0c] }
proc sba {a} {
  dm_w 0x38 0x147000
  dm_w 0x39 $a
  for {set i 0} {$i < 50} {incr i} { if {([dm_r 0x38] & 0x200000) == 0} break }
  if {([dm_r 0x38] & 0x7000) != 0} { return 0xEEEEEEEE }
  return [expr {[dm_r 0x3c]}]
}
dm_w 0x10 1
echo [format {R %08x %08x %08x} [sba $::env(PASS)] [sba $::env(FAIL)] [sba $::env(SKIP)]]
shutdown
