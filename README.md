# CANopenNode v4.x Protocol Stack for Zephyr RTOS

## What is this

[CANopenNode](https://github.com/CANopenNode/CANopenNode) is a free and open source CANopen
protocol stack written in C. This repo, CANopenNodeZephyr, is the glue layer that connects it
to the [Zephyr RTOS](https://github.com/zephyrproject-rtos/zephyr). It has the Zephyr CAN driver,
Kconfig options, CMake build files, and a working sample.

This code has been tested on STM32F072 (bxCAN), STM32H7(M_CAN), and FRDM-MCXN947 (FlexCAN) series. 

### Files

| Path | What it does |
|---|---|
| `CANopenNode/` | Upstream CANopenNode v4.x (git submodule) |
| `src/CO_driver.c` | Zephyr CAN driver glue: TX workqueue, RX filters, mutexes |
| `src/canopen_leds.c` | CiA 303-3 LED indicators over GPIO |
| `src/canopen_sync.c` | Separate SYNC producer/consumer thread |
| `src/canopen_storage.c` | OD storage (0x1010/0x1011) over the Zephyr settings subsystem (NVS) |
| `src/canopen_program.c` | CiA 302-3 program download (0x1F50/0x1F51/0x1F56/0x1F57) into the MCUboot secondary slot |
| `include/canopennode.h` | Public API: storage, program download, LEDs |
| `include/CO_driver_target.h` | Zephyr-specific macros and types (`CO_storage_entry_t`) |
| `Kconfig` | All `CONFIG_CANOPENNODE_*` options |
| `zephyr/module.yml` | Zephyr module config |
| `samples/canopennode/` | Sample app with OD, LEDs, storage and program download |
| `doc/canopen_program_download_host.md` | Host-side protocol for program download |

License: **Apache-2.0**

### Object dictionary storage

With `CONFIG_CANOPENNODE_STORAGE=y` (the default when `CONFIG_SETTINGS` is on),
`canopen_storage_init()` attaches handlers to OD 0x1010/0x1011 and loads stored
data through the Zephyr settings subsystem (for example NVS on the board's
`storage` partition). Call it once after `CO_new()` and before `CO_CANopenInit()`,
with one `CO_storage_entry_t` per storage group (key `canopen/<key>`):

```c
static CO_storage_t storage;
static CO_storage_entry_t entries[] = {{
	.addr = &OD_PERSIST_COMM, .len = sizeof(OD_PERSIST_COMM),
	.subIndexOD = 2, .attr = CO_storage_cmd | CO_storage_restore,
	.key = "comm",
}};
```

- Writing `0x65766173` ("save") to 0x1010:01 stores all entries; 0x1010:02 and above
  store the entries whose `subIndexOD` matches.
- Writing `0x64616F6C` ("load") to 0x1011 deletes the stored data; the compiled-in
  defaults apply after the next reset.
- Stored data whose size no longer matches the entry (the OD changed) is ignored,
  and the failed entries are returned in `err_info` to be reported as an EMCY.
- `canopen_storage_save()` lets the application store entries itself.

Boards without a storage partition can build the sample with `prj_no_storage.conf`.
The sample ships with `native_sim.conf` as a reference config for simulation builds.

---


## How to add it to your Zephyr workspace

### Method 1: As a West project

Add this to your workspace `west.yml`:

```yaml
manifest:
  projects:
    - name: canopennodezephyr
      url: https://github.com/zephyrproject-rtos/CANopenNodeZephyr.git
      revision: main
      submodules:
        - path: CANopenNode
      path: custom/canopennodezephyr
```

Then:

```bash
west update
```

### Method 2: As a submanifest

Make `zephyr/submanifests/canopennodezephyr.yaml` with same content as above,
then `west update`.

## Build and flash

### Quick start for any board with CAN

```bash
west build -b <board> custom/canopennodezephyr/samples/canopennode
west flash
```

### NXP FRDM-MCXN947

Has onboard CAN (FlexCAN). Build and flash:

```bash
west build -p always -b frdm_mcxn947/mcxn947/cpu0 \
    custom/canopennodezephyr/samples/canopennode
west flash
```

User LEDs: `led0` = red, `led1` = green (CANopen status LEDs per CiA 303-3).


---

## Config options

All from `Kconfig`. Set in `prj.conf` or with `-DCONFIG_<NAME>=<value>` on the build line.

| Option | Type | Default | What it does |
|---|---|---|---|
| `CANOPENNODE` | bool | n | Enable CANopenNode |
| `CANOPENNODE_SDO_BUFFER_SIZE` | int | 32 | SDO buffer size (7-889 bytes) |
| `CANOPENNODE_TRACE_BUFFER_SIZE` | int | 100 | Trace buffer in bytes |
| `CANOPENNODE_TX_WORKQUEUE_STACK_SIZE` | int | 512 | TX workqueue thread stack |
| `CANOPENNODE_TX_WORKQUEUE_PRIORITY` | int | 0 / -1 | TX workqueue priority |
| `CANOPENNODE_STORAGE` | bool | y* | OD 0x1010/0x1011 store/restore via the settings subsystem (needs `SETTINGS`) |
| `CANOPENNODE_LEDS` | bool | y | CiA 303-3 LED indicators |
| `CANOPENNODE_LEDS_BICOLOR` | bool | n | Handle LEDs as one bicolor LED |
| `CANOPENNODE_SYNC_THREAD` | bool | n | Separate SYNC thread |
| `CANOPENNODE_PROGRAM_DOWNLOAD` | bool | y* | CiA 302-3 program download (needs `BOOTLOADER_MCUBOOT` and `IMG_MANAGER`) |
| `CANOPEN_NODE_ID` | int | 10 | CANopen Node ID (1-127) |

\* `y` only when the listed dependencies are enabled.

### Example: change node ID, turn off LEDs

```bash
west build -b frdm_mcxn947/mcxn947/cpu0 \
    custom/canopennodezephyr/samples/canopennode \
    -- -DCONFIG_CANOPEN_NODE_ID=42 -DCONFIG_CANOPENNODE_LEDS=n
```

## License

Apache-2.0, see [LICENSE](LICENSE).
