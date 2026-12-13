# 1.4.0
  * Fixed Performance NIC side-panel mini graph to render upload speed overlay alongside download and track paired Rx/Tx peak scaling
  * Added default-visible `Network` column in Processes (aligned with `Performance/NetworkUseBits`) with unprivileged TCP tracking and opt-in `pkexec` root elevation for TCP + UDP/QUIC across all users
  * Added `Settings` tab grouping General, Performance, and Processes options, plus opt-in background graph logging (default off)

# 1.3.0
  * Overhauled Processes Disk % calculation using read/write-separated, cancelled-write-netted, physical-device-bounded I/O stats
  * Added CPU usage scale toggle in Processes (`All cores (100%)` vs `Per core (100% * N)`) with toolbar/menu controls and persisted setting
  * Fixed Processes column sorting, alignment, grouping, cycle guards, thread-safe UID lookup, long process names, and filtered status-bar task/thread counts
  * Added Disk Average Response Time (`await`) metric and `/dev/mapper` / Flatpak device-mapper resolution in Performance -> Disk
  * Added non-root udev DMI fallback for Memory DIMM slot count and speed
  * Made Performance detail pane scrollable, clamped restored/default window geometry to screen bounds, and enabled live hover tooltip updates on graphs
  * Updated `flake.nix` / `flake.lock` nixpkgs input to `nixos-unstable`

# 1.0.8
  * Added localization support based on the system locale for:
    * Simplified Chinese
    * Czech
  * Added shared, text/code and data/stack memory columns to the process table and tree
    * Existing saved column layouts are migrated safely to the new column schema
  * Improved consistency when switching between flat and tree process views
  * Performance side panel context menu now follows the configured group order
  * Added detection for guests running under Apple Virtualization
  * Packaging support for openSUSE distro

# 1.0.7
  * Performance side panel is now resizable
  * Implemented compressed memory support
  * Visual improvements of process tree
  * Refactored run new task

# 1.0.6
  * Memory view now shows compressed memory when zswap is used
  * Implemented Intel GPU backend

# 1.0.5
  * Perf -> Network:
      * Show all IPv6 addrs instead of just the first one
      * Implemented toggle between bytes vs bits for NICs
  * UI: minor visual fixes of services table
  * Implemented ability to reorder performance widgets in side panel
  * Expose more NVML metrics: freq and power usage
  * Support for AMD GPUs via AMDSMI

# 1.0.4
  * Services control (via d-bus / systemctl)
  * Option to display stats for each swap device separately
  * Dynamically load / unload swap devices as they are added / disabled
  * Notify user when they try to send signal to processes owned by different UID
  * Run new task option
  * Open terminal option
  * New icon
  * IO metrics for processes
  * Updated virtual GPU / CD driver blacklist

# 1.0.3
  * Performance improvements (app uses less RAM and CPU now)
  * Fixed various visual glitches (graphs now look better)
  * Fixed disk enumeration logic

# 1.0.2
  * Improved context menu (copy, confirmations)
  * Show if running as root in title
  * Implemented tree view in processes list
  * Persistent table header settings
  * Added 15s interval
  * Moved interval settings to context menus

# 1.0.1

  * New color scheme dialog allowing users to override colors
  * Improved support for light theme
  * Improved services tab (faster refresh and search)
  * Support for DRM GPUs
