// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Advanced Micro Devices, Inc. All rights reserved

#define XDP_PLUGIN_SOURCE

#include "xdp/profile/plugin/aie_dtrace/aie_dtrace_metadata.h"

#include <algorithm>
#include <set>
#include <sstream>

#include <boost/algorithm/string.hpp>

#include "core/common/config_reader.h"
#include "core/common/message.h"
#include "xdp/profile/database/database.h"
#include "xdp/profile/database/static_info/aie_util.h"
#include "xdp/profile/plugin/aie_dtrace/util/aie_dtrace_util.h"
#include "xdp/profile/plugin/vp_base/profiling_runtime_config.h"

namespace xdp {
  using severity_level = xrt_core::message::severity_level;

  static const std::set<std::string>& bandwidthMetricSets()
  {
    static const std::set<std::string> metrics = {
      "ddr_bandwidth", "read_bandwidth", "write_bandwidth",
      "peak_read_bandwidth", "peak_write_bandwidth",
      "plio_read_bandwidth",
      "detailed_ddr_read_bandwidth", "detailed_ddr_write_bandwidth", "off"};
    return metrics;
  }

  static const std::set<std::string>& coreMetricSets()
  {
    static const std::set<std::string> metrics = {
      "compute_io_bound", "detailed_compute_io_bound", "off"};
    return metrics;
  }

  static constexpr const char* DETAILED_COMPUTE_IO_BOUND_METRIC_SET = "detailed_compute_io_bound";

  uint8_t AieDtraceMetadata::availableCoreRows(const aie::driver_config& config)
  {
    const int aboveStart =
        std::max(0, static_cast<int>(config.num_rows) - static_cast<int>(config.aie_tile_row_start));
    return static_cast<uint8_t>(std::min<int>(config.aie_tile_num_rows, aboveStart));
  }

  static constexpr const char* INPUT_PORTS_METRIC_SET = "input_ports";
  static constexpr const char* MEMORY_CONFLICTS_METRIC_SET = "memory_conflicts";

  // True when one of the ';' separated mem tile settings requests a given metric.
  bool settingsRequestMetric(const std::vector<std::string>& metricsSettings,
                             const std::string& metric)
  {
    for (const auto& setting : metricsSettings) {
      std::vector<std::string> parts;
      boost::split(parts, setting, boost::is_any_of(":"));
      for (const auto& part : parts) {
        if (part == metric)
          return true;
      }
    }
    return false;
  }

  bool settingsRequestL2L2Transfer(const std::vector<std::string>& metricsSettings)
  {
    for (const auto& setting : metricsSettings) {
      std::vector<std::string> parts;
      boost::split(parts, setting, boost::is_any_of(":"));
      for (const auto& part : parts) {
        if (part == INPUT_PORTS_METRIC_SET)
          return true;
      }
    }
    return false;
  }

  // Mem tile (L2) metric sets other than L2-L2 transfers, which is selected by
  // INPUT_PORTS_METRIC_SET above and handled separately. output_channels_details
  // measures a single MM2S channel: port running, memory starvation, stream
  // backpressure, raw lock stall, and lock stall excluding starvation and
  // backpressure. mm2s_channels_details is an alias, matching the pair of names
  // aie_profile uses for the same events.
  static const std::set<std::string>& memTileMetricSets()
  {
    static const std::set<std::string> metrics = {
      "output_channels_details", "mm2s_channels_details", "off"};
    return metrics;
  }

  AieDtraceMetadata::AieDtraceMetadata(uint64_t deviceID, void* handle)
    : deviceID(deviceID)
    , handle(handle)
  {
    xrt_core::message::send(severity_level::info, "XRT", "Parsing AIE dtrace metadata.");
    VPDatabase* db = VPDatabase::Instance();

    metadataReader = (db->getStaticInfo()).getAIEmetadataReader(deviceID);
    if (!metadataReader)
      return;

    checkDtraceSettings();
    configMetrics.resize(NUM_MODULES);
    clockFreqMhz = (db->getStaticInfo()).getClockRateMHz(deviceID, false);

    const bool usingBlob = profiling_runtime_config::has_control_instrumentation();
    const auto& ci = profiling_runtime_config::control_instrumentation();
    const auto& runs = ci.profile_runs;

    // The start column describes the design, so it applies whether the metric
    // sets come from the blob or from xrt.ini.
    configStartCol = ci.start_col;

    const bool useProfileRuns = usingBlob && ci.has_explicit_profile_runs && !runs.empty();
    multiInference = useProfileRuns;

    // configMetrics describes the hardware context as a whole: it is what
    // isConfigured() gates on and what createAIEProfileConfig() reports. A
    // profile_runs sequence has no single answer for it, so resolve it from the
    // first inference (falling back to any top-level key the sequence omits)
    // and let the per-inference differences live in metricSelections instead.
    const auto& effAieTile = (useProfileRuns && runs[0].aie_tile.has_value())
        ? runs[0].aie_tile : ci.aie_tile;
    const auto& effInterfaceTile = (useProfileRuns && runs[0].interface_tile.has_value())
        ? runs[0].interface_tile : ci.interface_tile;
    const auto& effMemTile = (useProfileRuns && runs[0].mem_tile.has_value())
        ? runs[0].mem_tile : ci.mem_tile;

    // Core (aie) tile metrics (e.g. compute_io_bound). Only used to enable the
    // metric; the CT writer places the tiles in the design's first column.
    std::vector<std::string> aieMetricsSettings;
    if (usingBlob && effAieTile.has_value() && !effAieTile->empty()) {
      xrt_core::message::send(severity_level::info, "XRT",
          "AIE dtrace: using aie_tile metric '" + *effAieTile
          + "' from Debug.profiling_runtime_config.");
      aieMetricsSettings = getSettingsVector("all:" + *effAieTile);
    }
    else {
      const std::string tileBasedAie =
          xrt_core::config::get_aie_dtrace_settings_tile_based_aie_metrics();
      if (!tileBasedAie.empty())
        aieMetricsSettings = getSettingsVector(tileBasedAie);
    }
    getConfigMetricsForAIETiles(CORE_MODULE_IDX, aieMetricsSettings);

    std::vector<std::string> metricsSettings;
    if (usingBlob && effInterfaceTile.has_value() && !effInterfaceTile->empty()) {
      xrt_core::message::send(severity_level::info, "XRT",
          "AIE dtrace: using interface_tile metric '" + *effInterfaceTile
          + "' from Debug.profiling_runtime_config.");
      metricsSettings = getSettingsVector("all:" + *effInterfaceTile);
    }
    else {
      const std::string tileBased =
          xrt_core::config::get_aie_dtrace_settings_tile_based_interface_tile_metrics();
      if (!tileBased.empty())
        metricsSettings = getSettingsVector(tileBased);
      // No implicit interface-tile default: when nothing is configured we leave
      // metricsSettings empty so the context resolves to an empty MetricSelection.
      // With aie_dtrace=true this yields a timestamps-only CT (no performance
      // counters). Bandwidth counters are only programmed when explicitly
      // requested via the blob or tile_based_interface_tile_metrics.
    }

    getConfigMetricsForInterfaceTiles(SHIM_MODULE_IDX, metricsSettings);

    // Memory tile / L2-L2: blob and xrt.ini are separate config sources. If either
    // mem_tile or memory_tile_input_ports is present and non-empty in control_instrumentation,
    // the whole mem-tile config must come from the blob. Otherwise
    // tile_based_memory_tile_metrics, memory_tile_input_ports and
    // memory_tile_conflict_points must be in xrt.ini. Memory conflicts follow the
    // same rules as L2-L2 but with memory_tile_conflict_points, and are requested
    // with a ';' list (e.g. input_ports;memory_conflicts).
    const std::string memTileSettings =
        xrt_core::config::get_aie_dtrace_settings_tile_based_memory_tile_metrics();
    const auto iniMemTileSettingsVec = getSettingsVector(memTileSettings);
    const bool iniL2L2Enabled = !memTileSettings.empty()
        && settingsRequestL2L2Transfer(iniMemTileSettingsVec);
    const bool iniConflictsEnabled = !memTileSettings.empty()
        && settingsRequestMetric(iniMemTileSettingsVec, MEMORY_CONFLICTS_METRIC_SET);
    const std::string iniPorts =
        xrt_core::config::get_aie_dtrace_settings_memory_tile_input_ports();
    const bool iniPortsSet = !iniPorts.empty();
    const bool iniPointsSet =
        !xrt_core::config::get_aie_dtrace_settings_memory_tile_conflict_points().empty();
    // The design points (which memory tile ports exist) are a property of the
    // design, so they stay global even when the metric sets vary per inference;
    // only whether to instrument them in a given inference is per-entry.
    const bool anyRunWantsL2L2 = useProfileRuns
        && std::any_of(runs.begin(), runs.end(), [this](const auto& r) {
             return r.mem_tile.has_value()
                 && settingsRequestL2L2Transfer(getSettingsVector(*r.mem_tile));
           });
    const bool anyRunWantsConflicts = useProfileRuns
        && std::any_of(runs.begin(), runs.end(), [this](const auto& r) {
             return r.mem_tile.has_value()
                 && settingsRequestMetric(getSettingsVector(*r.mem_tile), MEMORY_CONFLICTS_METRIC_SET);
           });

    if (useProfileRuns
        && std::any_of(runs.begin(), runs.end(), [](const auto& r) {
             return r.memory_tile_input_ports.has_value() && !r.memory_tile_input_ports->empty();
           })) {
      xrt_core::message::send(severity_level::warning, "XRT",
          "AIE dtrace: memory_tile_input_ports inside a profile_runs entry is not supported; "
          "design points are taken from control_instrumentation.memory_tile_input_ports "
          "(or AIE_dtrace_settings.memory_tile_input_ports) for every inference.");
    }

    if (useProfileRuns
        && std::any_of(runs.begin(), runs.end(), [](const auto& r) {
             return r.memory_tile_conflict_points.has_value()
                 && !r.memory_tile_conflict_points->empty();
           })) {
      xrt_core::message::send(severity_level::warning, "XRT",
          "AIE dtrace: memory_tile_conflict_points inside a profile_runs entry is not supported; "
          "conflict points are taken from control_instrumentation.memory_tile_conflict_points "
          "(or AIE_dtrace_settings.memory_tile_conflict_points) for every inference.");
    }

    const bool blobPortsSet = usingBlob && ci.memory_tile_input_ports.has_value()
                           && !ci.memory_tile_input_ports->empty();
    const bool blobPointsSet = usingBlob && ci.memory_tile_conflict_points.has_value()
                            && !ci.memory_tile_conflict_points->empty();
    const bool memTileFieldFromBlob = usingBlob && effMemTile.has_value()
                                   && !effMemTile->empty();
    const bool memTileUsesBlob = usingBlob
        && (memTileFieldFromBlob || blobPortsSet || blobPointsSet
            || anyRunWantsL2L2 || anyRunWantsConflicts);

    if (memTileUsesBlob) {
      std::vector<std::string> ignoredIniKeys;
      if (!memTileSettings.empty())
        ignoredIniKeys.push_back("tile_based_memory_tile_metrics");
      if (iniPortsSet)
        ignoredIniKeys.push_back("memory_tile_input_ports");
      if (iniPointsSet)
        ignoredIniKeys.push_back("memory_tile_conflict_points");
      if (!ignoredIniKeys.empty())
        xrt_core::message::send(severity_level::warning, "XRT",
            "AIE dtrace: profiling_runtime_config.control_instrumentation contains mem tile "
            "settings, so these AIE_dtrace_settings keys in xrt.ini are ignored: "
            + boost::algorithm::join(ignoredIniKeys, ", ") + ".");
    }

    // Mem tile settings that are not L2-L2 select a per-tile counter metric set such
    // as output_channels_details. Both families program the same mem tile performance
    // counters, so only one can be active: L2-L2 takes precedence and the other is
    // refused rather than left to fight over counters 0-3.
    std::vector<std::string> memTileMetricsSettings;

    bool l2L2FromBlob = false;
    bool conflictsFromBlob = false;
    if (memTileUsesBlob) {
      const bool blobEnablesL2L2 = anyRunWantsL2L2
          || (memTileFieldFromBlob
              && settingsRequestL2L2Transfer(getSettingsVector(*effMemTile)));
      const bool blobEnablesConflicts = anyRunWantsConflicts
          || (memTileFieldFromBlob
              && settingsRequestMetric(getSettingsVector(*effMemTile), MEMORY_CONFLICTS_METRIC_SET));

      if (blobEnablesL2L2) {
        l2L2TransferEnabled = true;
        l2L2FromBlob = true;
        xrt_core::message::send(severity_level::info, "XRT",
            "AIE dtrace: enabling L2-L2 via mem_tile metric '"
            + std::string(INPUT_PORTS_METRIC_SET)
            + "' from Debug.profiling_runtime_config.");
      } else if (memTileFieldFromBlob && !blobEnablesConflicts) {
        xrt_core::message::send(severity_level::info, "XRT",
            "AIE dtrace: using mem_tile metric '" + *effMemTile
            + "' from Debug.profiling_runtime_config.");
        // Keep a leading column. A bare metric still means every column.
        // Prefixing "all:" would hide that column.
        memTileMetricsSettings = getSettingsVector(*effMemTile);
      }
      if (blobEnablesConflicts) {
        memoryConflictsEnabled = true;
        conflictsFromBlob = true;
        xrt_core::message::send(severity_level::info, "XRT",
            "AIE dtrace: enabling memory conflicts via mem_tile metric '"
            + std::string(MEMORY_CONFLICTS_METRIC_SET)
            + "' from Debug.profiling_runtime_config.");
        // Pass the list through. The filter below drops memory_conflicts, and
        // a column in front of the other metric stays (5:output_channels_details).
        if (memTileFieldFromBlob && !blobEnablesL2L2)
          memTileMetricsSettings = getSettingsVector(*effMemTile);
      }
    }
    else {
      l2L2TransferEnabled = iniL2L2Enabled;
      memoryConflictsEnabled = iniConflictsEnabled;
      if (!iniL2L2Enabled && !memTileSettings.empty())
        memTileMetricsSettings = getSettingsVector(memTileSettings);
    }

    // Memory conflicts are not a per-tile metric set; keep them out of that parser.
    memTileMetricsSettings.erase(
        std::remove_if(memTileMetricsSettings.begin(), memTileMetricsSettings.end(),
            [](const std::string& setting) {
              return settingsRequestMetric(std::vector<std::string>{setting},
                                           MEMORY_CONFLICTS_METRIC_SET);
            }),
        memTileMetricsSettings.end());

    if (l2L2TransferEnabled && !memTileMetricsSettings.empty()) {
      xrt_core::message::send(severity_level::warning, "XRT",
          "AIE dtrace: L2-L2 transfers and a per-tile mem tile metric set cannot be "
          "captured together, because both program the same mem tile performance "
          "counters. Keeping L2-L2 and ignoring the other mem tile metric set.");
      memTileMetricsSettings.clear();
    }

    getConfigMetricsForMemTiles(MEM_TILE_MODULE_IDX, memTileMetricsSettings);

    if (blobPortsSet && !l2L2FromBlob) {
      xrt_core::message::send(severity_level::error, "XRT",
          "AIE dtrace: profiling_runtime_config.control_instrumentation.memory_tile_input_ports "
          "is set but mem_tile is not 'input_ports'. Set "
          "\"mem_tile\": \"input_ports\" under control_instrumentation to enable L2-L2.");
    }

    if (iniPortsSet && !iniL2L2Enabled && !memTileUsesBlob) {
      xrt_core::message::send(severity_level::error, "XRT",
          "AIE dtrace: AIE_dtrace_settings.memory_tile_input_ports is set but "
          "tile_based_memory_tile_metrics does not include 'input_ports'. Add "
          "tile_based_memory_tile_metrics=all:input_ports (or equivalent) to enable L2-L2.");
    }

    if (blobPointsSet && !conflictsFromBlob) {
      xrt_core::message::send(severity_level::error, "XRT",
          "AIE dtrace: profiling_runtime_config.control_instrumentation."
          "memory_tile_conflict_points is set but mem_tile does not include "
          "'memory_conflicts'. Ignoring memory_tile_conflict_points.");
    }

    if (iniPointsSet && !iniConflictsEnabled && !memTileUsesBlob) {
      xrt_core::message::send(severity_level::error, "XRT",
          "AIE dtrace: AIE_dtrace_settings.memory_tile_conflict_points is set but "
          "tile_based_memory_tile_metrics does not include 'memory_conflicts'. "
          "Ignoring memory_tile_conflict_points.");
    }

    if (l2L2TransferEnabled) {
      const std::string portsStr = profiling_runtime_config::resolveMemoryTileInputPorts();
      const auto designPoints = aie::dtrace::parseL2L2DesignPoints(portsStr);
      if (designPoints.empty()) {
        if (portsStr.empty()) {
          if (l2L2FromBlob) {
            xrt_core::message::send(severity_level::error, "XRT",
                "AIE dtrace: profiling_runtime_config.control_instrumentation.mem_tile is "
                "'input_ports' but memory_tile_input_ports is missing or empty. Add design points "
                "as a {column,row:port} list under control_instrumentation "
                "(e.g. \"memory_tile_input_ports\": \"{1,1:2},{5,1:1},{5,1:2}\"). "
                "L2-L2 counters will not be appended to the CT.");
          } else {
            xrt_core::message::send(severity_level::error, "XRT",
                "AIE dtrace: AIE_dtrace_settings.tile_based_memory_tile_metrics includes "
                "'input_ports' but memory_tile_input_ports is missing or empty. Add design points "
                "as a {column,row:port} list in xrt.ini "
                "(e.g. memory_tile_input_ports={1,1:2},{5,1:1},{5,1:2}). "
                "L2-L2 counters will not be appended to the CT.");
          }
        } else {
          xrt_core::message::send(severity_level::warning, "XRT",
              "AIE dtrace: L2-L2 is enabled but memory_tile_input_ports is invalid "
              "(expected {column,row:port} entries; column is partition-relative, "
              "0 = partition start). "
              "L2-L2 counters will not be appended to the CT.");
        }
        l2L2TransferEnabled = false;
      }
    }

    if (memoryConflictsEnabled) {
      const std::string pointsStr = profiling_runtime_config::resolveMemoryTileConflictPoints();
      if (pointsStr.empty()) {
        xrt_core::message::send(severity_level::error, "XRT",
            conflictsFromBlob
              ? "AIE dtrace: profiling_runtime_config.control_instrumentation.mem_tile "
                "includes 'memory_conflicts' but memory_tile_conflict_points is missing or empty "
                "(e.g. \"memory_tile_conflict_points\": \"{1,1:all},{5,1:all}\"). "
                "Memory conflicts will not be monitored."
              : "AIE dtrace: AIE_dtrace_settings.tile_based_memory_tile_metrics includes "
                "'memory_conflicts' but memory_tile_conflict_points is missing or empty "
                "(e.g. memory_tile_conflict_points={1,1:all},{5,1:all}). "
                "Memory conflicts will not be monitored.");
        memoryConflictsEnabled = false;
      }
      else {
        std::vector<std::string> droppedEntries;
        const auto parsedTiles =
            aie::dtrace::parseMemoryConflictPoints(pointsStr, &droppedEntries);
        if (parsedTiles.empty()) {
          xrt_core::message::send(severity_level::error, "XRT",
              "AIE dtrace: memory_tile_conflict_points has no usable entries. "
              "Memory conflicts will not be monitored.");
          memoryConflictsEnabled = false;
        }
        else if (!droppedEntries.empty()) {
          const std::string rule = parsedTiles.front().allTiles
              ? "AIE dtrace: memory_tile_conflict_points has an {all:<bank>} entry, which "
                "covers every memtile, so entries before it are dropped and entries after "
                "it are not read."
              : "AIE dtrace: memory_tile_conflict_points allows one entry per memtile, so only "
                "the first entry for each tile is used.";
          xrt_core::message::send(severity_level::warning, "XRT",
              rule + " Ignoring: " + boost::algorithm::join(droppedEntries, ", ") + ".");
        }
      }
    }

    // Built last so it sees the final l2L2TransferEnabled, which the design
    // point validation above can still turn back off.
    if (useProfileRuns) {
      metricSelections.reserve(runs.size());
      for (size_t i = 0; i < runs.size(); ++i)
        metricSelections.push_back(buildSelectionFromProfileRun(runs[i], i));
    }
    else {
      metricSelections.push_back(buildSelectionFromConfigMetrics());
    }

    dropDetailedComputeIoBoundWithoutEnoughRows();

    if (useProfileRuns) {
      std::stringstream msg;
      msg << "AIE dtrace: profile_runs configures " << metricSelections.size()
          << " inferences per kernel, one per metric set:";
      for (size_t i = 0; i < metricSelections.size(); ++i)
        msg << "\n  inference " << i << ": "
            << metricSelections[i].describe();
      xrt_core::message::send(severity_level::info, "XRT", msg.str());
    }

    xrt_core::message::send(severity_level::info, "XRT", "Finished parsing AIE dtrace metadata.");
  }

  // detailed_compute_io_bound programs rows R..R+3 as a unit, so it runs only when all
  // of them are core rows. The other metric sets are left exactly as configured.
  void AieDtraceMetadata::dropDetailedComputeIoBoundWithoutEnoughRows()
  {
    auto& coreMetrics = configMetrics[CORE_MODULE_IDX];
    const bool inSelections = std::any_of(metricSelections.begin(), metricSelections.end(),
        [](const MetricSelection& s) {
          return s.coreMetricSet == DETAILED_COMPUTE_IO_BOUND_METRIC_SET;
        });
    const bool inConfigMetrics = std::any_of(coreMetrics.begin(), coreMetrics.end(),
        [](const auto& entry) { return entry.second == DETAILED_COMPUTE_IO_BOUND_METRIC_SET; });
    if (!inSelections && !inConfigMetrics)
      return;

    const auto config = metadataReader->getDriverConfig();
    const uint8_t available = availableCoreRows(config);
    if (available >= DETAILED_COMPUTE_IO_BOUND_CORE_ROWS)
      return;

    std::vector<size_t> droppedInferences;
    for (size_t i = 0; i < metricSelections.size(); ++i) {
      if (metricSelections[i].coreMetricSet == DETAILED_COMPUTE_IO_BOUND_METRIC_SET) {
        metricSelections[i].coreMetricSet.clear();
        droppedInferences.push_back(i);
      }
    }

    for (auto itr = coreMetrics.begin(); itr != coreMetrics.end();) {
      if (itr->second == DETAILED_COMPUTE_IO_BOUND_METRIC_SET)
        itr = coreMetrics.erase(itr);
      else
        ++itr;
    }

    std::stringstream msg;
    msg << "AIE dtrace: aie_tile=" << DETAILED_COMPUTE_IO_BOUND_METRIC_SET << " needs "
        << static_cast<int>(DETAILED_COMPUTE_IO_BOUND_CORE_ROWS)
        << " core rows from aie_tile_row_start=" << static_cast<int>(config.aie_tile_row_start)
        << ", but only " << static_cast<int>(available) << " are available (aie_tile_num_rows="
        << static_cast<int>(config.aie_tile_num_rows) << ", num_rows="
        << static_cast<int>(config.num_rows) << "); " << DETAILED_COMPUTE_IO_BOUND_METRIC_SET
        << " is disabled";
    if (multiInference && !droppedInferences.empty()) {
      msg << " for profile_runs inference(s) ";
      for (size_t i = 0; i < droppedInferences.size(); ++i)
        msg << (i > 0 ? ", " : "") << droppedInferences[i];
    }
    msg << ". Other metrics are unaffected.";
    xrt_core::message::send(severity_level::warning, "XRT", msg.str());
  }

  std::string MetricSelection::describe() const
  {
    std::stringstream msg;
    const char* sep = "";

    if (includeBandwidth) {
      msg << "interface_tile=" << bandwidthMetricSet
          << ":" << static_cast<int>(bandwidthChannel);
      sep = ", ";
    }
    if (!coreMetricSet.empty()) {
      msg << sep << "aie_tile=" << coreMetricSet;
      sep = ", ";
    }
    if (includeL2L2) {
      msg << sep << "mem_tile=" << INPUT_PORTS_METRIC_SET;
      sep = ", ";
    }
    if (includeMemoryConflicts) {
      msg << sep << "mem_tile=" << MEMORY_CONFLICTS_METRIC_SET;
      sep = ", ";
    }
    if (!memTileMetricSet.empty())
      msg << sep << "mem_tile=" << memTileMetricSet
          << ":" << static_cast<int>(memTileChannel);

    const std::string out = msg.str();
    return out.empty() ? std::string("no metrics") : out;
  }

  // Reduce the whole-context config maps to the one selection that every
  // inference shares. This is the single-configuration form: the CT is the same
  // no matter how many times the kernel runs.
  MetricSelection AieDtraceMetadata::buildSelectionFromConfigMetrics()
  {
    MetricSelection selection;

    for (const auto& tc : getConfigMetricsVec(CORE_MODULE_IDX)) {
      selection.coreMetricSet = tc.second;
      break;
    }

    // Interface-tile bandwidth metrics are configured by default unless the user
    // turned interface tiles off, which leaves the shim config map empty.
    const auto shimConfigMetrics = getConfigMetricsVec(SHIM_MODULE_IDX);
    selection.includeBandwidth = !shimConfigMetrics.empty();

    if (selection.includeBandwidth) {
      selection.bandwidthMetricSet = shimConfigMetrics.front().second;
      // The detailed_ddr_*_bandwidth metric sets carry a DMA channel in their
      // ":<channel>" suffix, which getConfigMetricsForInterfaceTiles stored in
      // configChannel0 keyed by tile.
      const auto& shimTile = shimConfigMetrics.front().first;
      for (const auto& tc : configChannel0) {
        if ((tc.first.col == shimTile.col) && (tc.first.row == shimTile.row)) {
          selection.bandwidthChannel = tc.second;
          break;
        }
      }
    }

    selection.includeL2L2 = l2L2TransferEnabled;
    selection.includeMemoryConflicts = memoryConflictsEnabled;

    // Per-tile mem tile counters (output_channels_details / mm2s_channels_details).
    // L2-L2 and these share the mem tile performance counters, and the constructor
    // already drops the per-tile set when L2-L2 is enabled for this configuration.
    const auto memTileConfigMetrics = getConfigMetricsVec(MEM_TILE_MODULE_IDX);
    if (!memTileConfigMetrics.empty()) {
      selection.memTileMetricSet = memTileConfigMetrics.front().second;
      const auto& memTile = memTileConfigMetrics.front().first;
      for (const auto& tc : configChannel0) {
        if ((tc.first.col == memTile.col) && (tc.first.row == memTile.row)) {
          selection.memTileChannel = tc.second;
          break;
        }
      }
      // An empty list means every partition column. A named-column setting
      // copies those columns; "all" leaves the list empty.
      if (!memTileAllColumns) {
        for (const auto& tc : memTileConfigMetrics)
          selection.memTileColumns.push_back(tc.first.col);
      }
    }

    return selection;
  }

  // Resolve one profile_runs entry. Unlike the single-configuration form these
  // are not routed through getConfigMetricsFor*Tiles: the CT writer derives its
  // own tiles, so all that is needed here is the metric set names and the DMA
  // channel carried in the interface tile's ":<channel>" suffix.
  MetricSelection
  AieDtraceMetadata::buildSelectionFromProfileRun(
      const profiling_runtime_config::profile_run_t& run, size_t index) const
  {
    const std::string scope = "profile_runs[" + std::to_string(index) + "]";
    MetricSelection selection;

    if (run.interface_tile.has_value() && !run.interface_tile->empty()) {
      std::vector<std::string> parts;
      boost::split(parts, *run.interface_tile, boost::is_any_of(":"));

      // PLIO columns come from plip_info.json, not the partition shim tiles.
      // Resolve them onto this inference so a later profile_runs entry is not
      // dropped just because an earlier entry had no interface_tile.
      const auto plio = resolvePlioColumns(parts);
      if (plio.isPlio) {
        if (plio.metric != "off") {
          selection.includeBandwidth = true;
          selection.bandwidthMetricSet = plio.metric;
          // Keep an empty map rather than falling back to the shared one, which
          // describes a different inference.
          selection.plioChannels = plio.channelsByColumn;
          if (!plio.channelsByColumn.empty()) {
            xrt_core::message::send(severity_level::info, "XRT",
                "AIE dtrace: " + scope + " '" + plio.metric + "' on "
                + std::to_string(plio.channelsByColumn.size()) + " PLIO columns.");
          }
        }
      }
      else {
        const std::string& metricSet = parts.front();

        if (!isBandwidthMetricSet(metricSet)) {
          xrt_core::message::send(severity_level::warning, "XRT",
              "AIE dtrace: " + scope + ".interface_tile='" + *run.interface_tile
              + "' is not a known interface tile metric set; no bandwidth counters "
                "will be programmed for that inference.");
        }
        else if (metricSet != "off") {
          selection.includeBandwidth = true;
          selection.bandwidthMetricSet = metricSet;

          if (parts.size() > 1) {
            try {
              selection.bandwidthChannel = aie::convertStringToUint8(parts[1]);
            }
            catch (const std::invalid_argument&) {
              xrt_core::message::send(severity_level::warning, "XRT",
                  "AIE dtrace: channel '" + parts[1] + "' in " + scope
                  + ".interface_tile is not an integer; using channel 0.");
            }
          }
        }
      }
    }

    if (run.aie_tile.has_value() && !run.aie_tile->empty()) {
      // Accept "all:<metric>" as well as a bare "<metric>", matching what
      // getConfigMetricsForAIETiles allows for the single-configuration form.
      std::vector<std::string> parts;
      boost::split(parts, *run.aie_tile, boost::is_any_of(":"));
      const std::string& metricSet = parts.back();

      if (!isCoreMetricSet(metricSet)) {
        xrt_core::message::send(severity_level::warning, "XRT",
            "AIE dtrace: " + scope + ".aie_tile='" + *run.aie_tile
            + "' is not a known core (aie) tile metric set. Supported: compute_io_bound, "
            "detailed_compute_io_bound, off.");
      }
      else if (metricSet != "off") {
        selection.coreMetricSet = metricSet;
      }
    }

    if (run.mem_tile.has_value() && !run.mem_tile->empty()) {
      // A ';' list can request more than one mem tile feature, the same way
      // tile_based_memory_tile_metrics does (e.g. "input_ports;memory_conflicts").
      const auto memSettings = getSettingsVector(*run.mem_tile);
      const bool wantsL2L2 = settingsRequestL2L2Transfer(memSettings);
      const bool wantsConflicts =
          settingsRequestMetric(memSettings, MEMORY_CONFLICTS_METRIC_SET);
      if (wantsL2L2)
        selection.includeL2L2 = l2L2TransferEnabled;
      if (wantsConflicts)
        selection.includeMemoryConflicts = memoryConflictsEnabled;

      // Whatever is left is a per-tile metric set. L2-L2 already owns counters
      // 0-3, so that set is refused when both were requested. memory_conflicts
      // uses counter 4 and stays.
      std::string perTileSetting;
      for (const auto& setting : memSettings) {
        if (setting.empty()
            || settingsRequestL2L2Transfer({setting})
            || settingsRequestMetric({setting}, MEMORY_CONFLICTS_METRIC_SET))
          continue;
        perTileSetting = setting;
        break;
      }

      if (selection.includeL2L2 && !perTileSetting.empty()) {
        xrt_core::message::send(severity_level::warning, "XRT",
            "AIE dtrace: " + scope + " requests L2-L2 and a per-tile mem tile metric "
            "set. Keeping L2-L2 and ignoring '" + perTileSetting + "'.");
        perTileSetting.clear();
      }

      if (!perTileSetting.empty()) {
        std::vector<std::string> parts;
        boost::split(parts, perTileSetting, boost::is_any_of(":"));
        auto metricPos = std::find_if(parts.begin(), parts.end(),
            [this](const std::string& part) { return isMemTileMetricSet(part); });

        if (metricPos == parts.end()) {
          xrt_core::message::send(severity_level::warning, "XRT",
              "AIE dtrace: " + scope + ".mem_tile='" + *run.mem_tile
              + "' is not a known mem tile metric set. Supported: input_ports, "
                "memory_conflicts, output_channels_details, mm2s_channels_details, off.");
        }
        else if (*metricPos != "off") {
          selection.memTileMetricSet = *metricPos;
          // A column ahead of the metric names one column. "all" and a bare
          // metric leave memTileColumns empty, which means every partition column.
          if ((metricPos != parts.begin()) && (parts.front().compare("all") != 0)) {
            try {
              selection.memTileColumns.push_back(aie::convertStringToUint8(parts.front()));
            }
            catch (const std::invalid_argument&) {
              xrt_core::message::send(severity_level::warning, "XRT",
                  "AIE dtrace: column '" + parts.front() + "' in " + scope
                  + ".mem_tile is not an integer; using every partition column.");
            }
          }
          auto channelPos = std::next(metricPos);
          if (channelPos != parts.end()) {
            try {
              const uint8_t requested = aie::convertStringToUint8(*channelPos);
              if (requested < NUM_MEM_TILE_DMA_CHANNELS)
                selection.memTileChannel = requested;
              else
                xrt_core::message::send(severity_level::warning, "XRT",
                    "AIE dtrace: mem tile MM2S channel " + std::to_string(requested)
                    + " in " + scope + ".mem_tile is out of range (0-"
                    + std::to_string(NUM_MEM_TILE_DMA_CHANNELS - 1)
                    + "). Using channel 0.");
            }
            catch (const std::invalid_argument&) {
              xrt_core::message::send(severity_level::warning, "XRT",
                  "AIE dtrace: channel '" + *channelPos + "' in " + scope
                  + ".mem_tile is not an integer; using channel 0.");
            }
          }
        }
      }
    }

    return selection;
  }

  void AieDtraceMetadata::checkDtraceSettings()
  {
    using boost::property_tree::ptree;
    const std::set<std::string> validSettings {
      "tile_based_interface_tile_metrics",
      "tile_based_aie_metrics",
      "tile_based_memory_tile_metrics",
      "memory_tile_input_ports",
      "memory_tile_conflict_points",
      "configure_aie_hardware",
      "config_one_partition",
    };

    auto tree = xrt_core::config::detail::get_ptree_value("AIE_dtrace_settings");
    if (auto val = tree.get_optional<bool>("config_one_partition"))
      configOnePartition = *val;

    for (ptree::iterator pos = tree.begin(); pos != tree.end(); pos++) {
      if (validSettings.find(pos->first) == validSettings.end()) {
        std::stringstream msg;
        msg << "The setting AIE_dtrace_settings." << pos->first << " is not recognized. "
            << "Please check the spelling and compare to supported list:";
        for (auto it = validSettings.cbegin(); it != validSettings.cend(); it++)
          msg << ((it == validSettings.cbegin()) ? " " : ", ") << *it;
        xrt_core::message::send(severity_level::warning, "XRT", msg.str());
      }
    }
  }

  std::vector<std::string>
  AieDtraceMetadata::getSettingsVector(std::string settingsString) const
  {
    if (settingsString.empty())
      return {};
    std::vector<std::string> settingsVector;
    boost::replace_all(settingsString, " ", "");
    boost::split(settingsVector, settingsString, boost::is_any_of(";"));
    return settingsVector;
  }

  bool AieDtraceMetadata::isBandwidthMetricSet(const std::string& metricSet) const
  {
    return bandwidthMetricSets().count(metricSet) > 0;
  }

  bool AieDtraceMetadata::isCoreMetricSet(const std::string& metricSet) const
  {
    return coreMetricSets().count(metricSet) > 0;
  }

  AieDtraceMetadata::plio_column_selection_t
  AieDtraceMetadata::resolvePlioColumns(const std::vector<std::string>& tokens) const
  {
    plio_column_selection_t result;

    // Locate the plio_read_bandwidth token in "<colspec>:<metric>[:<ch0>[:<ch1>]]".
    int metricIdx = -1;
    for (size_t k = 0; k < tokens.size(); ++k) {
      if (xdp::aie::dtrace::isPlioBandwidthMetric(tokens[k])) {
        metricIdx = static_cast<int>(k);
        break;
      }
    }
    if (metricIdx < 0)
      return result;

    result.isPlio = true;
    result.metric = tokens[metricIdx];
    const std::string& metric = result.metric;

    // Trailing tokens are user-specified south channels (max two: 6 shim counters / 3 per port).
    static constexpr size_t MAX_PLIO_PORTS = 2;
    std::vector<uint8_t> userChannels;
    for (size_t k = metricIdx + 1; k < tokens.size() && userChannels.size() < MAX_PLIO_PORTS; ++k) {
      try {
        userChannels.push_back(aie::convertStringToUint8(tokens[k]));
      }
      catch (const std::invalid_argument&) {
        xrt_core::message::send(severity_level::warning, "XRT",
            "AIE dtrace: ignoring non-integer PLIO channel '" + tokens[k] + "'.");
      }
    }

    // Leading tokens select the column(s): "all", "<col>", or "<minCol>:<maxCol>".
    // A bare metric with no column prefix is treated as "all".
    bool allCols = (metricIdx == 0) || (tokens[0] == "all");
    bool rangeCols = false;
    uint8_t singleCol = 0, minCol = 0, maxCol = 0;
    if (!allCols) {
      try {
        if (metricIdx >= 2) {
          rangeCols = true;
          minCol = aie::convertStringToUint8(tokens[0]);
          maxCol = aie::convertStringToUint8(tokens[1]);
        }
        else {
          singleCol = aie::convertStringToUint8(tokens[0]);
        }
      }
      catch (const std::invalid_argument&) {
        xrt_core::message::send(severity_level::warning, "XRT",
            "AIE dtrace: invalid column specification for PLIO metric, ignoring setting.");
        return result;  // Consumed as a (malformed) PLIO setting.
      }
    }

    auto plioPorts = xdp::aie::dtrace::parsePlioInfoJson();
    if (plioPorts.empty()) {
      xrt_core::message::send(severity_level::warning, "XRT",
          "AIE dtrace: no PLIO ports found in overlay metadata for metric set " + metric + ".");
      return result;
    }

    // Aggregate the JSON-declared south channels per selected column (preserving order).
    std::map<uint8_t, std::vector<uint8_t>> columnChannels;
    for (const auto& port : plioPorts) {
      if (!allCols) {
        if (rangeCols && (port.column < minCol || port.column > maxCol))
          continue;
        if (!rangeCols && port.column != singleCol)
          continue;
      }
      auto& chans = columnChannels[port.column];
      if (std::find(chans.begin(), chans.end(), port.channel) == chans.end())
        chans.push_back(port.channel);
    }

    for (auto& [col, jsonChannels] : columnChannels) {
      // Only channels present in the parsed metadata are ever monitored (no invented
      // fallback). Without a suffix we take the column's first two metadata channels;
      // ":<chA>[:<chB>]" selects specific metadata channels (e.g. to cover the rest of
      // a column that declares more than two channels across separate runs).
      std::vector<uint8_t> channels;
      if (userChannels.empty()) {
        channels = jsonChannels;
      }
      else {
        for (uint8_t ch : userChannels) {
          if (std::find(jsonChannels.begin(), jsonChannels.end(), ch) != jsonChannels.end())
            channels.push_back(ch);
        }
      }

      if (channels.size() > MAX_PLIO_PORTS)
        channels.resize(MAX_PLIO_PORTS);

      if (channels.empty()) {
        // Requested channels are not declared for this column in the metadata; skip it.
        continue;
      }

      result.channelsByColumn[col] = std::move(channels);
    }

    return result;
  }

  bool AieDtraceMetadata::addPlioBandwidthTiles(int moduleIdx,
      const std::vector<std::string>& tokens)
  {
    const auto resolved = resolvePlioColumns(tokens);
    if (!resolved.isPlio)
      return false;

    for (const auto& [col, channels] : resolved.channelsByColumn) {
      tile_type tile;
      tile.col = col;
      tile.row = 0;

      auto tileItr = std::find_if(configMetrics[moduleIdx].begin(),
          configMetrics[moduleIdx].end(), compareTileByLocMap(tile));
      if (tileItr != configMetrics[moduleIdx].end()) {
        xrt_core::message::send(severity_level::warning, "XRT",
            "Tile " + std::to_string(tile.col) + ",0 is already configured with metric set "
            + configMetrics[moduleIdx][tile] + ". Ignoring setting for set " + resolved.metric + ".");
        continue;
      }

      configMetrics[moduleIdx][tile] = resolved.metric;
      configChannel0[tile] = channels.front();
      configChannel1[tile] = channels.back();
      configPlioChannels[tile] = channels;
    }

    return true;
  }

  bool AieDtraceMetadata::isMemTileMetricSet(const std::string& metricSet) const
  {
    return memTileMetricSets().count(metricSet) > 0;
  }

  void AieDtraceMetadata::getConfigMetricsForMemTiles(int moduleIdx,
      const std::vector<std::string>& metricsSettings)
  {
    if (metricsSettings.empty())
      return;

    // Accepted forms, mirroring the interface tile parser:
    //   all:<metric>[:<channel>]       every mem tile column in the partition
    //   <column>:<metric>[:<channel>]  a single column
    //   <metric>[:<channel>]           bare, treated as all
    // Only one mem tile metric set is programmed per run: it consumes the whole
    // combo block of every tile it touches, so a second set has nothing left.
    std::string metricSet;
    uint8_t channel = 0;
    bool allColumns = true;
    std::vector<uint8_t> columns;

    for (const auto& setting : metricsSettings) {
      std::vector<std::string> parts;
      boost::split(parts, setting, boost::is_any_of(":"));

      auto metricPos = std::find_if(parts.begin(), parts.end(),
          [this](const std::string& part) { return isMemTileMetricSet(part); });
      if (metricPos == parts.end())
        continue;

      if (metricPos->compare("off") == 0)
        return;

      metricSet = *metricPos;

      // Anything ahead of the metric selects columns; "all" means the partition.
      if ((metricPos != parts.begin()) && (parts.front().compare("all") != 0)) {
        try {
          columns.push_back(aie::convertStringToUint8(parts.front()));
          allColumns = false;
        }
        catch (std::invalid_argument const&) {
          xrt_core::message::send(severity_level::warning, "XRT",
              "Column specification in tile_based_memory_tile_metrics is not an "
              "integer and hence ignored.");
        }
      }

      // Anything after the metric is the MM2S channel to monitor.
      auto channelPos = std::next(metricPos);
      if (channelPos != parts.end()) {
        try {
          uint8_t requested = aie::convertStringToUint8(*channelPos);
          if (requested < NUM_MEM_TILE_DMA_CHANNELS) {
            channel = requested;
          }
          else {
            xrt_core::message::send(severity_level::warning, "XRT",
                "AIE dtrace: mem tile MM2S channel " + std::to_string(requested)
                + " is out of range (0-"
                + std::to_string(NUM_MEM_TILE_DMA_CHANNELS - 1)
                + "). Using channel 0.");
          }
        }
        catch (std::invalid_argument const&) {
          xrt_core::message::send(severity_level::warning, "XRT",
              "Channel ID specification in tile_based_memory_tile_metrics is not "
              "an integer and hence ignored.");
        }
      }
      break;
    }

    if (metricSet.empty()) {
      xrt_core::message::send(severity_level::warning, "XRT",
          "AIE dtrace: no valid mem tile metric set found in "
          "tile_based_memory_tile_metrics. Supported: output_channels_details, "
          "mm2s_channels_details, off.");
      return;
    }

    memTileAllColumns = allColumns;
    if (allColumns)
      columns.assign(1, MEM_TILE_METRIC_COL);

    const uint8_t row = metadataReader->getDriverConfig().mem_row_start;
    for (uint8_t col : columns) {
      tile_type tile;
      tile.col = col;
      tile.row = row;
      configMetrics[moduleIdx][tile] = metricSet;
      configChannel0[tile] = channel;
    }

    xrt_core::message::send(severity_level::info, "XRT",
        "AIE dtrace: enabled mem tile metric set '" + metricSet
        + "' on MM2S channel " + std::to_string(channel) + ".");
  }

  void AieDtraceMetadata::getConfigMetricsForAIETiles(int moduleIdx,
      const std::vector<std::string>& metricsSettings)
  {
    if (metricsSettings.empty())
      return;

    // These settings only enable/disable the metric; the tiles themselves are
    // fixed, and the CT writer decides which ones the chosen metric set needs.
    std::string metricSet;
    for (const auto& setting : metricsSettings) {
      std::vector<std::string> parts;
      boost::split(parts, setting, boost::is_any_of(":"));
      // Accept "all:<metric>", "<col>:<metric>", or bare "<metric>".
      const std::string& candidate = parts.back();
      if (isCoreMetricSet(candidate)) {
        metricSet = candidate;
        break;
      }
    }

    if (metricSet.empty()) {
      xrt_core::message::send(severity_level::warning, "XRT",
          "AIE dtrace: no valid core (aie) tile metric set found in "
          "tile_based_aie_metrics. Supported: compute_io_bound, detailed_compute_io_bound, "
          "off.");
      return;
    }

    if (metricSet == "off")
      return;

    tile_type tile;
    tile.col = CORE_METRIC_COL;
    tile.row = CORE_METRIC_ROW;
    tile.active_core = true;
    configMetrics[moduleIdx][tile] = metricSet;

    xrt_core::message::send(severity_level::info, "XRT",
        "AIE dtrace: enabled core (aie) tile metric set '" + metricSet + "'.");
  }

  void AieDtraceMetadata::getConfigMetricsForInterfaceTiles(int moduleIdx,
      const std::vector<std::string>& metricsSettings)
  {
    if (metricsSettings.empty())
      return;

    std::vector<std::vector<std::string>> metrics(metricsSettings.size());
    std::vector<bool> handled(metricsSettings.size(), false);

    // Pass 0: PLIO bandwidth metrics are driven by plip_info.json (overlay metadata),
    // not by the AIE control-config interface tiles, so handle them up front and skip
    // them in the generic column/channel passes below.
    for (size_t i = 0; i < metricsSettings.size(); ++i) {
      boost::split(metrics[i], metricsSettings[i], boost::is_any_of(":"));
      handled[i] = addPlioBandwidthTiles(moduleIdx, metrics[i]);
    }

    // Pass 1: all:<metric>[:<channel0>[:<channel1>]]
    for (size_t i = 0; i < metricsSettings.size(); ++i) {
      if (handled[i])
        continue;

      if (metrics[i][0].compare("all") != 0)
        continue;
      if (metrics[i].size() < 2 || !isBandwidthMetricSet(metrics[i][1]))
        continue;

      bool foundChannels = false;
      uint8_t channelId0 = 0;
      uint8_t channelId1 = 1;
      if (metrics[i].size() > 2) {
        try {
          foundChannels = true;
          channelId0 = aie::convertStringToUint8(metrics[i][2]);
          channelId1 = (metrics[i].size() < 4) ? channelId0 : aie::convertStringToUint8(metrics[i][3]);
        }
        catch (std::invalid_argument const&) {
          foundChannels = false;
          xrt_core::message::send(severity_level::warning, "XRT",
              "Channel ID specification in tile_based_interface_tile_metrics "
              "is not an integer and hence ignored.");
        }
      }

      std::vector<tile_type> tiles;
      if (foundChannels)
        tiles = metadataReader->getInterfaceTiles("all", "all", metrics[i][1], channelId0);
      else
        tiles = metadataReader->getInterfaceTiles("all", "all", metrics[i][1]);

      for (auto& t : tiles) {
        auto tileItr = std::find_if(configMetrics[moduleIdx].begin(),
            configMetrics[moduleIdx].end(), compareTileByLocMap(t));

        if (tileItr == configMetrics[moduleIdx].end()) {
          configMetrics[moduleIdx][t] = metrics[i][1];
          configChannel0[t] = channelId0;
          configChannel1[t] = channelId1;
        }
        else {
          xrt_core::message::send(severity_level::warning, "XRT",
              "Tile " + std::to_string(t.col) + "," + std::to_string(t.row)
              + " is already configured with metric set " + configMetrics[moduleIdx][t]
              + ". Ignoring setting for set " + metrics[i][1] + ".");
        }
      }
    }

    // Pass 2: <mincolumn>:<maxcolumn>:<metric>[:<channel0>[:<channel1>]]
    for (size_t i = 0; i < metricsSettings.size(); ++i) {
      if (handled[i])
        continue;
      if ((metrics[i][0].compare("all") == 0) || (metrics[i].size() < 3))
        continue;

      uint8_t maxCol = 0;
      try {
        maxCol = aie::convertStringToUint8(metrics[i][1]);
      }
      catch (std::invalid_argument const&) {
        continue;
      }

      if (!isBandwidthMetricSet(metrics[i][2]))
        continue;

      uint8_t minCol = 0;
      try {
        minCol = aie::convertStringToUint8(metrics[i][0]);
      }
      catch (std::invalid_argument const&) {
        xrt_core::message::send(severity_level::warning, "XRT",
            "Minimum column specification in tile_based_interface_tile_metrics "
            "is not an integer and hence skipped.");
        continue;
      }

      bool foundChannels = false;
      uint8_t channelId0 = 0;
      uint8_t channelId1 = 1;
      if (metrics[i].size() > 3) {
        try {
          foundChannels = true;
          channelId0 = aie::convertStringToUint8(metrics[i][3]);
          channelId1 = (metrics[i].size() == 4) ? channelId0 : aie::convertStringToUint8(metrics[i][4]);
        }
        catch (std::invalid_argument const&) {
          foundChannels = false;
          xrt_core::message::send(severity_level::warning, "XRT",
              "Channel ID specification in tile_based_interface_tile_metrics "
              "is not an integer and hence ignored.");
        }
      }

      int16_t channelNum = foundChannels ? channelId0 : -1;
      auto tiles = metadataReader->getInterfaceTiles("all", "all", metrics[i][2],
          channelNum, true, minCol, maxCol);

      for (auto& t : tiles) {
        configMetrics[moduleIdx][t] = metrics[i][2];
        configChannel0[t] = channelId0;
        configChannel1[t] = channelId1;
      }
    }

    // Pass 3: <singleColumn>:<metric>[:<channel0>[:<channel1>]]
    for (size_t i = 0; i < metricsSettings.size(); ++i) {
      if (handled[i])
        continue;
      bool isRangeSpecification = false;
      if (metrics[i].size() >= 3) {
        try {
          (void)aie::convertStringToUint8(metrics[i][0]);
          (void)aie::convertStringToUint8(metrics[i][1]);
          isRangeSpecification = true;
        }
        catch (std::invalid_argument const&) {
          isRangeSpecification = false;
        }
      }

      if (isRangeSpecification || (metrics[i].size() == 4) || (metrics[i].size() < 2)
          || (metrics[i][0].compare("all") == 0))
        continue;
      if (!isBandwidthMetricSet(metrics[i][1]))
        continue;

      uint8_t col = 0;
      try {
        col = aie::convertStringToUint8(metrics[i][1]);
        xrt_core::message::send(severity_level::warning, "XRT",
            "tile_based_interface_tile_metrics: invalid format. Ignored: "
            + metricsSettings[i]);
        continue;
      }
      catch (std::invalid_argument const&) {
        try {
          col = aie::convertStringToUint8(metrics[i][0]);
        }
        catch (std::invalid_argument const&) {
          xrt_core::message::send(severity_level::warning, "XRT",
              "Column specification in tile_based_interface_tile_metrics "
              "is not an integer and hence skipped.");
          continue;
        }

        bool foundChannels = false;
        uint8_t channelId0 = 0;
        uint8_t channelId1 = 1;
        if (metrics[i].size() > 2) {
          try {
            foundChannels = true;
            channelId0 = aie::convertStringToUint8(metrics[i][2]);
            channelId1 = (metrics[i].size() == 3) ? channelId0 : aie::convertStringToUint8(metrics[i][3]);
          }
          catch (std::invalid_argument const&) {
            foundChannels = false;
            xrt_core::message::send(severity_level::warning, "XRT",
                "Channel ID specification in tile_based_interface_tile_metrics "
                "is not an integer and hence ignored.");
          }
        }

        int16_t channelNum = foundChannels ? channelId0 : -1;
        auto tiles = metadataReader->getInterfaceTiles("all", "all", metrics[i][1],
            channelNum, true, col, col);

        for (auto& t : tiles) {
          configMetrics[moduleIdx][t] = metrics[i][1];
          configChannel0[t] = channelId0;
          configChannel1[t] = channelId1;
        }
      }
    }

    const std::string defaultSet = "peak_read_bandwidth";
    bool showWarning = true;
    std::vector<tile_type> offTiles;
    const auto& metricVec = bandwidthMetricSets();

    for (auto& tileMetric : configMetrics[moduleIdx]) {
      if (tileMetric.second.empty() || tileMetric.second.compare("off") == 0) {
        offTiles.push_back(tileMetric.first);
        continue;
      }

      if (metricVec.count(tileMetric.second) == 0) {
        if (showWarning) {
          std::string msg = "Unable to find interface_tile metric set " + tileMetric.second
              + ". Using default of " + defaultSet + ". ";
          xrt_core::message::send(severity_level::warning, "XRT", msg);
          showWarning = false;
        }
        tileMetric.second = defaultSet;
      }
    }

    for (auto& t : offTiles)
      configMetrics[moduleIdx].erase(t);
  }

  std::vector<std::pair<tile_type, std::string>>
  AieDtraceMetadata::getConfigMetricsVec(int module)
  {
    if (module < 0 || module >= static_cast<int>(configMetrics.size()))
      return {};
    return {configMetrics[module].begin(), configMetrics[module].end()};
  }

  aie::driver_config
  AieDtraceMetadata::getAIEConfigMetadata()
  {
    return metadataReader->getDriverConfig();
  }

  std::unique_ptr<const AIEProfileFinalConfig>
  AieDtraceMetadata::createAIEProfileConfig()
  {
    std::map<tile_type, uint32_t> emptyBytes;
    std::map<tileKey, LatencyConfig> emptyLatency;
    return std::make_unique<const AIEProfileFinalConfig>(
        configMetrics, configChannel0, configChannel1,
        metadataReader->getAIETileRowOffset(), emptyBytes, emptyLatency);
  }

} // namespace xdp
