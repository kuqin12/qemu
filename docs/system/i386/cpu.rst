.. include:: ../cpu-models-x86.rst.inc

Experimental TCG STM calls
--------------------------

``qemu-system-x86_64`` supports an opt-in, bounded STM execution path::

   -accel tcg -cpu qemu64,vendor=GenuineIntel,vmx=on,x-stm=on

This is a firmware-testing facility, not general-purpose Intel VMX support.
Without ``x-stm``, the existing VMX advertisement/storage-only behavior is
unchanged. Do not use this facility as a security boundary.

The supported path is a 64-bit, CPL0 VMX-root VMCALL which activates the
dual-monitor treatment, followed by a 64-bit VM entry which deactivates it
and returns to VMX root. QEMU executes the guest instructions at the MSEG
header's entry point; it does not implement or synthesize STM/SEA API replies.
The transition uses the SMM address space, saves caller state in the current
VMCS, and loads the MSEG CR3, GDT, segments, stack and instruction pointer.
The implementation follows Intel SDM Volume 3C, sections 32.15.6 and 32.15.7.

Firmware must provide:

* An enabled, locked IA32_FEATURE_CONTROL and valid VMX control registers.
* Page-aligned VMXON and VMCS regions initialized with the advertised revision.
* A clear current VMCS with supported VM-exit controls.
* An MSEG header/image and page tables, with IA32_SMM_MONITOR_CTL programmed
  from SMM. Its revision must match IA32_VMX_MISC[63:32], which advertises
  MSEG revision 0 for compatibility with STM/SEA images. This is independent
  of the VMCS revision in IA32_VMX_BASIC. The header must select IA-32e mode.
* A monitor that restores guest state using VMLAUNCH/VMRESUME with
  ``deactivate dual-monitor treatment`` set. The executive-VMCS pointer must
  identify the VMXON region. Per SDM 32.15.4.7, the VMCS-link pointer selects
  the current VMCS after returning to VMX root; ``-1`` leaves no current VMCS.
  VMCS backing memory is opaque. Do not infer a field value from zeroed memory.

VMXON/OFF, VMCLEAR, VMPTRLD/ST and VMREAD/WRITE are provided for this path,
including high-half VMCS field accesses and copying a cleared VMCS into MSEG.
The opaque VMCS uses one guest-memory page; per-CPU VMX/STM state is included
in migration and reset. Ordinary SMIs outside an STM call still use the
existing SMM handler and RSM path.

Limitations
~~~~~~~~~~~

* No VMX non-root execution, persistent dual-monitor operation, SMM guests,
  EPT/VPID, event injection, or VMX operation inside an ordinary SMI handler.
* Only 64-bit callers, MSEG entry points, and returns are supported.
* VM-entry MSR lists support only restoring IA32_PERF_GLOBAL_CTRL to zero,
  as used by SEA. Other list operations are rejected.
* Invalid or unsupported return states fail without leaving the STM.
  Full hardware VM-entry-failure exits/VMX aborts are not modeled.
* TXT/GETSEC, a TXT heap, SMRR protection and SMM Code Access Check enforcement
  are **not** supplied by this option. An image that requires TXT launch state
  still needs a suitable platform setup; this option does not bypass its checks.

Regression coverage
~~~~~~~~~~~~~~~~~~~

With the x86-64 system TCG test toolchain configured, run::

   make -C build/tests/tcg/x86_64-softmmu run-stm run-stm-disabled

The freestanding test programs MSEG from a real SMI handler, executes a monitor
copied into MSEG, relocates its VMCS, returns three times through VM entry,
and checks guest-computed results, restored state, instruction failures and
the disabled-by-default behavior. It uses ``bios-microvm.bin`` to avoid
depending on SeaBIOS's SMM save-state layout. This is an architectural fixture,
not validation of a complete SEA image or TXT launch.

Synthetic TXT state for unchanged SEA test images
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Q35 can optionally supply the small subset of TXT state read by SEA's startup
code, without modifying the firmware::

   -machine q35,smm=on -accel tcg \
   -cpu qemu64,vendor=GenuineIntel,vmx=on,x-stm=on \
   -global mch.x-stm-test-txt=on

This separate option is disabled by default and prints a startup warning.
It exposes a read-only test window at ``0xfed30000`` containing TXT.STS with
SENTER_DONE set and SEXIT_DONE clear, and the TXT.HEAP.BASE/SIZE registers.
The synthetic heap at ``0xfed31000`` contains a version-3 BIOS-to-OS block
whose logical processor count is the initial ``-smp`` CPU count. CPU hotplug
and the other TXT heap blocks are not modeled.

**No measured launch has occurred.** This option does not implement GETSEC,
SINIT/ACM verification, TPM measurements, or TXT protections, and must never
be used to claim attestation trust. It is only a compatibility fixture for
executing unchanged test images. The image's remaining SMM descriptor and
resource validation still execute normally. Only TCG with SMM enabled
(or the qtest accelerator) supports this option.
It does not repair VMCS contents: an invalid return VMCS-link pointer still
fails VM entry and is reported with ``-d guest_errors``.
