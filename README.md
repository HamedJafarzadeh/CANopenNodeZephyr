# CANopenNode Protocol Stack for Zephyr RTOS

## What is this

[CANopenNode](https://github.com/CANopenNode/CANopenNode) is a free and open source CANopen
protocol stack written in C. This repo, CANopenNodeZephyr, is the glue layer that connects it
to the [Zephyr RTOS](https://github.com/zephyrproject-rtos/zephyr). It has the Zephyr CAN driver,
Kconfig options, CMake build files, and a working sample.

### Files

| Path | What it does |
|---|---|
| `CANopenNode/` | Upstream CANopenNode v4.x (git submodule) |
| `src/CO_driver.c` | Zephyr CAN driver glue: TX workqueue, RX filters, mutexes |
| `src/canopen_leds.c` | CiA 303-3 LED indicators over GPIO |
| `src/canopen_sync.c` | Separate SYNC producer/consumer thread |
| `include/CO_driver_target.h` | Zephyr-specific macros |
| `Kconfig` | All `CONFIG_CANOPENNODE_*` options |
| `zephyr/module.yml` | Zephyr module config |
| `samples/canopennode/` | Sample app with OD and LEDs |

License: **Apache-2.0**

### What is NOT included

The sample is kept simple on purpose. These features are left out so each project
can add them the way they need:

- **NVS storage** - saving the Object Dictionary to flash is not in the default
  sample. If you need it, add `CONFIG_CANOPENNODE_STORAGE=y`, enable the NVS and
  Settings subsystems, and make sure your board has a `storage` partition.
- **Firmware upgrade over CANopen** - not built in. This needs MCUboot, flash
  map, stream flash, and the `canopen` runner.

The sample ships with `native_sim.conf` as a reference config for simulation builds.

---

## What you need

- Zephyr SDK (>= 0.17.0) or a matching toolchain
- West (comes with the Zephyr workspace)
- Python 3.8+ and `canopen` + `python-can` for testing from a PC:
  ```bash
  pip install canopen python-can
  ```
- CAN hardware on your board (onboard transceiver or external one wired to CAN TX/RX)
- A host CAN adapter (SocketCAN, PCAN, Kvaser, etc.) for PC-side testing


## How to add it to your Zephyr workspace

### Method 1: As a West project

Add this to your workspace `west.yml`:

```yaml
manifest:
  projects:
    - name: canopennodezephyr
      url: https://github.com/vestas-wind-systems/CANopenNodeZephyr.git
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

### Method 3: Manual setup (no west needed)

If you already have a Zephyr workspace and do not want to use west, you can add the
module by hand.

1. Clone or copy this repo into your workspace:

   ```bash
   git clone --recurse-submodules \
       https://github.com/vestas-wind-systems/CANopenNodeZephyr.git \
       custom/canopennodezephyr
   ```

   The `--recurse-submodules` flag also pulls in `CANopenNode/` which is a git submodule.
   If you forgot the flag, run this inside the cloned folder:

   ```bash
   git submodule update --init
   ```

2. Tell Zephyr where to find it. There are two ways:

   **a) Set `ZEPHYR_MODULES` (quick, one-off)**

   ```bash
   export ZEPHYR_MODULES="$(pwd)/custom/canopennodezephyr"
   ```

   Add this to your shell profile (`~/.bashrc`, `~/.zshrc`, etc.) to make it permanent.

   **b) Add the path to your CMake project (per-app)**

   In your own app's `CMakeLists.txt`, before `find_package(Zephyr ...)`:

   ```cmake
   list(APPEND ZEPHYR_MODULES "${CMAKE_CURRENT_SOURCE_DIR}/../../custom/canopennodezephyr")
   ```

3. That's it. The file `zephyr/module.yml` in the repo tells Zephyr where the Kconfig
   and CMake files are, so the module is picked up automatically at build time.

   You can verify it works with:

   ```bash
   west build -t list_modules 2>/dev/null | grep canopen
   ```

   If you see `canopennodezephyr` in the output, the module is detected.

---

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

### STM32F072RB Discovery

Needs external CAN transceiver on `PB8` (CAN_RX) / `PB9` (CAN_TX).

```bash
west build -b stm32f072b_disco custom/canopennodezephyr/samples/canopennode
west flash
```

### STM32F3 Discovery

Needs external CAN transceiver on `PD0` (CAN_RX) / `PD1` (CAN_TX).

```bash
west build -b stm32f3_disco custom/canopennodezephyr/samples/canopennode
west flash
```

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
| `CANOPENNODE_STORAGE` | bool | y* | Store OD in NVS (needs `SETTINGS`, off in default sample) |
| `CANOPENNODE_STORAGE_HANDLER_ERASES_EEPROM` | bool | n | Erase EEPROM on write to 0x1011:01 |
| `CANOPENNODE_LEDS` | bool | y | CiA 303-3 LED indicators |
| `CANOPENNODE_LEDS_BICOLOR` | bool | n | Handle LEDs as one bicolor LED |
| `CANOPENNODE_SYNC_THREAD` | bool | n | Separate SYNC thread |
| `CANOPEN_NODE_ID` | int | 10 | CANopen Node ID (1-127) |

### Example: change node ID, turn off LEDs

```bash
west build -b frdm_mcxn947/mcxn947/cpu0 \
    custom/canopennodezephyr/samples/canopennode \
    -- -DCONFIG_CANOPEN_NODE_ID=42 -DCONFIG_CANOPENNODE_LEDS=n
```

## License

Apache-2.0, see [LICENSE](LICENSE).
