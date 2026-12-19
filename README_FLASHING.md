# Flashing (WebSerial, e.g. ESP Launchpad "DIY" tab) - NEVER tick "erase flash"

One time only (adds the new slot to the table; does not touch nvs/otadata/other apps):
  flash/partition-table.bin   ->  0x8000

Every update:
  xiaozhi.bin (from the Actions artifact)  ->  0x780000

Do NOT flash: bootloader (0x0), otadata (0xd000), nvs (0x9000), nvs_apps (0xff0000).

CLI equivalent:
  esptool.py -p PORT write_flash 0x8000 partition-table.bin
  esptool.py -p PORT write_flash 0x780000 xiaozhi.bin

Undo / safety net: flash flash/partition-table.ORIGINAL-backup.bin back to 0x8000.

Slot: 0x780000, size 0x800000 (ends 0xF80000). Largest possible without touching
nvs_apps (0xff0000) is 0x870000; keep both CSV files in sync if you change it.
Your launcher/boot-menu must select the partition "xiaozhi-gemini" (ota_8) to boot it.
