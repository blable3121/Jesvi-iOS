#include <Library/MemoryMapLib.h>

//
// The Galaxy Note20 Ultra's memory: S5E9830 (Exynos 990), 12 GB, from an SM-N986B's device tree (N986BXXSIHYH3).
//
// RamManagerDxe gives the rest of the RAM to UEFI: all of 0x80000000..0x100000000 and 0x880000000..0xB00000000 that is
// neither listed here nor named by the secure firmware. So what somebody else owns has to be listed, or the kernel is
// given it: the modem's, the sound processor's and the secure camera's memory, S-Boot's logs, EL2's.
//
STATIC
EFI_MEMORY_REGION_DESCRIPTOR
gMemoryDescriptor[] = {
  // Name, Address, Length, HobOption, ResourceType, ResourceAttribute, MemoryType, ArmAttribute

  // DDR Regions
  {"Debug Magic",        0x80000000, 0x00002000, AddMem, SYS_MEM, SYS_MEM_CAP, Reserv, NS_UNCACHED_UNBUFFERED}, // sec_debug_magic, kaslr
  {"EL2 Code (S20)",     0x83C80000, 0x00200000, AddMem, SYS_MEM, SYS_MEM_CAP, Reserv, WRITE_BACK},
  {"Secure Camera",      0x96000000, 0x03200000, AddMem, SYS_MEM, SYS_MEM_CAP, Reserv, NS_UNCACHED_UNBUFFERED},
  {"EL2 Code",           0xC1400000, 0x00200000, AddMem, SYS_MEM, SYS_MEM_CAP, Reserv, WRITE_BACK},
  {"S2MPU Table",        0xC1800000, 0x00300000, AddMem, SYS_MEM, SYS_MEM_CAP, Reserv, WRITE_BACK},
  {"Security Log",       0xC3000000, 0x00080000, AddMem, SYS_MEM, SYS_MEM_CAP, Reserv, NS_UNCACHED_UNBUFFERED},
  {"XNU Payload",        0xC4000000, 0x04000000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK}, // BootShim puts it here (PAYLOAD_BASE)
  {"Modem",              0xD0000000, 0x04000000, AddMem, SYS_MEM, SYS_MEM_CAP, Reserv, NS_UNCACHED_UNBUFFERED},
  {"UEFI FD",            0xE8000000, 0x00200000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK},
  {"DXE Heap",           0xE8200000, 0x03C00000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK},
  {"UEFI Stack",         0xEBE00000, 0x00040000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK},
  {"Debug Snapshot",     0xEBE40000, 0x013D0000, AddMem, SYS_MEM, SYS_MEM_CAP, Reserv, NS_UNCACHED_UNBUFFERED}, // (its start is under the heap)
  {"Camera",             0xED210000, 0x00100000, AddMem, SYS_MEM, SYS_MEM_CAP, Reserv, NS_UNCACHED_UNBUFFERED},
  {"Modem Shared",       0xF0000000, 0x00800000, AddMem, SYS_MEM, SYS_MEM_CAP, Reserv, NS_UNCACHED_UNBUFFERED},
  {"Display Reserved",   0xF1000000, 0x01194000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_THROUGH},
  {"RAM Partition",      0xF2194000, 0x00001000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK}, // TEMP: Needed for MMU to Pass.
  {"ABOX Shared",        0xF4200000, 0x00800000, AddMem, SYS_MEM, SYS_MEM_CAP, Reserv, NS_UNCACHED_UNBUFFERED},
  {"Modem Mailbox",      0xF6200000, 0x00001000, AddMem, SYS_MEM, SYS_MEM_CAP, Reserv, NS_UNCACHED_UNBUFFERED},
  {"ABOX Log",           0xF7FB0000, 0x00050000, AddMem, SYS_MEM, SYS_MEM_CAP, Reserv, NS_UNCACHED_UNBUFFERED},
  {"ABOX",               0xF8000000, 0x02A00000, AddMem, SYS_MEM, SYS_MEM_CAP, Reserv, NS_UNCACHED_UNBUFFERED},
  {"Debug Snapshot 2",   0xFD900000, 0x02700000, AddMem, SYS_MEM, SYS_MEM_CAP, Reserv, NS_UNCACHED_UNBUFFERED},
  {"EL2 Early Memory",   0xAFE800000,0x01800000, AddMem, SYS_MEM, SYS_MEM_CAP, Reserv, WRITE_BACK},

  // iRAM Regions
  {"IRAM",               0x02020000, 0x00018000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   DEVICE},
  {"NS_IRAM",            0x02038000, 0x00039000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},

  // Register Regions
  {"Chip Info",          0x10000000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"CMU PERIS",          0x10020000, 0x00004000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE}, // the watchdog's clock (the loader opens it)
  {"Watchdog",           0x10050000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"GICD",               0x10101000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"GICC",               0x10102000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"GICH",               0x10104000, 0x00002000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"GICV",               0x10106000, 0x00002000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"SYSREG PERIC0",      0x10420000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"SYSREG PERIC1",      0x10720000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"SYSREG HSI0",        0x10A20000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"USB DRD PHY",        0x10C00000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"USB DRD Link",       0x10E00000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"CMU HSI1",           0x13000000, 0x00008000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"SYSREG HSI1",        0x13020000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"UFS HCI",            0x13100000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"MSHC",               0x132E0000, 0x00002000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"UFS UniPro",         0x13180000, 0x00008000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"PMU",                0x15860000, 0x00004000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"PMU Interrupts",     0x15870000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE}, // the cores a run switched off (the loader takes them back)
  {"SYSREG CMGP",        0x15C20000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"Mailbox APM",        0x15900000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE}, // (this and the three added with it, the DPU's: for "oem registers")
  {"DPU Scalers",        0x19040000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"Decon",              0x19050000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"DPU Channels",       0x19090000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"SysMMU DPU",         0x19100000, 0x00030000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"Clock Controller",   0x1A330000, 0x00008000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE}
};

VOID
GetMemoryMap (
  OUT EFI_MEMORY_REGION_DESCRIPTOR **MemoryDescriptor,
  OUT UINT8                         *MemoryDescriptorCount)
{
  // Pass Data
  *MemoryDescriptor      = gMemoryDescriptor;
  *MemoryDescriptorCount = ARRAY_SIZE (gMemoryDescriptor);
}
