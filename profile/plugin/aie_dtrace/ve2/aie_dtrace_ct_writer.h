// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Advanced Micro Devices, Inc. All rights reserved

#ifndef AIE_DTRACE_CT_WRITER_H
#define AIE_DTRACE_CT_WRITER_H

#include <cstdint>
#include <fstream>
#include <map>
#include <memory>
#include <regex>
#include <set>
#include <string>
#include <vector>

#include "aiebu/aiebu_assembler.h"
#include "xdp/profile/plugin/aie_dtrace/util/aie_dtrace_util.h"

namespace xdp {

// Forward declarations
class VPDatabase;
class AieDtraceMetadata;
struct AIECounter;
struct MetricSelection;

// All run objects of one kernel in one HW context, not an inference history.
struct CTRunMetadata {
  std::set<uint32_t> runIds;
  std::string elfUuid;  // Empty when the ELF has no usable configuration UUID.
};

/**
 * @brief Information about a SAVE_TIMESTAMPS instruction found in ASM files
 */
struct SaveTimestampInfo {
  uint32_t lineNumber;
  int optionalIndex;  // -1 if no index specified
};

/**
 * @brief Information about a counter for the CT file
 */
struct CTCounterInfo {
  uint8_t column;
  uint8_t row;
  uint8_t counterNumber;
  uint8_t channel;            // DMA channel number (0 or 1) for bandwidth metrics
  std::string module;
  uint64_t address;
  std::string metricSet;      // Metric set name for this counter
  std::string portDirection;  // "input"/"output" for throughput metrics (empty otherwise)
  std::string eventType;      // "running"/"stalled" for peak bandwidth metrics (empty otherwise)
};

/**
 * @brief Information about an ASM file and its associated counters
 */
struct ASMFileInfo {
  std::string filename;
  int asmId;                                    // Extracted from aie_runtime_control<id>.asm
  int ucNumber;                                 // UC start column (jprobe :ucN); from aiebu op_loc or asmId*4 (CSV)
  int colStart;                                 // Counter filter range start; from aiebu or asmId*4 (CSV)
  int colEnd;                                   // Inclusive end; op_loc: next UC start-1, else max(opLocMaxCol, max counter col); CSV: asmId-based + last UC extended
  /// Min/max AIE column from aiebu .dump (op_loc lineinfo.col); UINT32_MAX when built from CSV only
  uint32_t opLocMinCol = UINT32_MAX;
  uint32_t opLocMaxCol = 0;
  std::vector<SaveTimestampInfo> timestamps;   // SAVE_TIMESTAMPS lines
  std::vector<CTCounterInfo> counters;         // Filtered counters for this ASM
};

/**
 * @brief Register write operation for CT file begin block
 *
 * A mask other than 0xFFFFFFFF emits mask_write_reg instead of write_reg, which
 * is required for registers whose remaining fields belong to someone else.
 */
struct CTRegisterWrite {
  uint64_t address;
  uint32_t value;
  std::string comment;
  uint32_t mask = 0xFFFFFFFF;
};

/**
 * @brief Configuration for a single bandwidth counter in a shim tile
 * 
 * Direction is from AIE/application perspective:
 * - "input" = data read FROM DDR into AIE = MM2S channels (Memory-Mapped to Stream)
 * - "output" = data written TO DDR from AIE = S2MM channels (Stream to Memory-Mapped)
 * 
 * For VE2 shim tiles, DMA channels are accessed via stream switch ports:
 * - S2MM (master): Stream switch master port feeds data to DMA (output from AIE)
 * - MM2S (slave): Stream switch slave port receives data from DMA (input to AIE)
 * 
 * The dmaPortIndex is the physical stream switch port index that connects
 * to the DMA channel. This is architecture-specific.
 */
struct BandwidthCounterConfig {
  uint8_t counterNumber;   // Counter number (0-3)
  uint8_t channel;         // DMA channel number (0 or 1)
  uint8_t dmaPortIndex;    // Physical port index for stream switch (VE2-specific)
  bool isMaster;           // true=S2MM/output (master), false=MM2S/input (slave)
  std::string direction;   // "input" (MM2S) or "output" (S2MM)
  std::string eventType;   // "running" or "stalled"
};

/**
 * @brief A set of broadcast channels and the one direction they may leave by
 *
 * A module can carry several such groups at once, each headed a different way. They are
 * programmed together so that every direction is written once, with the union of the
 * groups it blocks, rather than once per group.
 */
struct BroadcastChannelGroup {
  uint32_t channels;  // Mask of the broadcast channels in this group
  int openDir;        // Direction to leave unblocked, or -1 to block all four
};

/**
 * @brief One detailed_compute_io_bound DMA tile: the DMA channel it watches and its counter names
 *
 * Each such tile watches one of its own DMA channels through core stream switch monitor
 * slot 0, and pairs the core's lock stall with two of that channel's memory module DMA
 * events (combo inputs B and D).
 */
struct DmaTileSpec {
  uint8_t rowOffset;          // Core rows above aie_tile_row_start
  uint8_t dmaChannel;         // DMA channel number within its direction (S2MM or MM2S)
  uint8_t portId;             // Core stream switch port id of the DMA channel
  bool isMaster;              // true for an S2MM (master) port, false for MM2S (slave)
  uint8_t comboEventB;        // Memory module DMA event ANDed with the lock stall in combo 0
  uint8_t comboEventD;        // Memory module DMA event ANDed with the lock stall in combo 1
  const char* dmaName;        // Counter name prefix, e.g. "s2mm0"
  const char* comboNameB;     // Combo 0 DMA event name, e.g. "stream_starvation"
  const char* comboNameD;     // Combo 1 DMA event name, e.g. "memory_backpressure"
  // The core_dma_running_cycles.json count that gates this tile's lock stall through
  // PERF_CNT_2, or nullptr to broadcast the raw lock stall
  uint64_t xdp::aie::dtrace::CoreDmaRunningCapture::* gateRunning;
};

/**
 * @brief PERF_CNT_2 thresholds for the gated lock stall of one detailed_compute_io_bound DMA tile
 *
 * Loaded from core_dma_running_cycles.json. Each value is the channel's Port_Running count
 * of the interval that starts at a probe (or at the begin block); 0xFFFFFFFF stands for an
 * interval with no count, so PERF_CNT_2 never fires and the gate stays open.
 */
struct LockStallGate {
  std::string dmaName;                            // e.g. "s2mm0"
  uint64_t tileAddress = 0;                       // Core tile base address
  uint32_t beginEventValue = 0xFFFFFFFF;          // Threshold until the first probe
  std::map<uint32_t, uint32_t> eventValueAfterLine;  // Probe asm line -> next threshold
};

/**
 * @class AieDtraceCTWriter
 * @brief Generates CT (CERT Tracing) files for VE2 AIE profiling
 *
 * This class searches for aie_runtime_control<id>.asm files in the current
 * working directory, parses SAVE_TIMESTAMPS instructions, retrieves configured
 * AIE counters, and generates a CT file that can capture performance counter
 * data at each SAVE_TIMESTAMPS instruction.
 */
class AieDtraceCTWriter {
public:
  /**
   * @brief Constructor
   * @param database Pointer to the VPDatabase for accessing counter configuration
   * @param metadata Pointer to AieDtraceMetadata for AIE configuration info
   * @param deviceId The device ID for which to generate the CT file
   * @param startCol Absolute start column of the hw_context partition; added to
   *                 relative counter columns so the CT file contains absolute
   *                 hardware addresses regardless of where XRT placed the partition
   * @param designStart Partition-relative column the design starts at, from
   *                    aie::dtrace::getDesignStartCol
   */
  AieDtraceCTWriter(VPDatabase* database,
                     std::shared_ptr<AieDtraceMetadata> metadata,
                     uint64_t deviceId,
                     uint8_t startCol,
                     uint8_t designStart);

  /**
   * @brief Destructor
   */
  ~AieDtraceCTWriter() = default;

  /**
   * @brief Generate the CT file using the default output path
   * @return true if CT file was generated successfully, false otherwise
   */
  bool generate();

  /**
   * @brief Generate the CT file at a caller-specified path
   * @param outputPath Full path for the generated CT file
   * @return true if CT file was generated successfully, false otherwise
   */
  bool generate(const std::string& outputPath);

  /**
   * @brief Generate the CT file using op_loc data from aiebu_assembler
   * @param outputPath Full path for the generated CT file
   * @param opLocations Vector of op_loc from aiebu_assembler::get_op_locations
   * @return true if CT file was generated successfully, false otherwise
   */
  bool generate(const std::string& outputPath,
                const std::vector<aiebu::aiebu_assembler::op_loc>& opLocations);

  /**
   * @brief Generate a self-contained CT file for bandwidth metrics
   * 
   * This method generates a CT file that configures a fixed set of 4 performance
   * counters and 4 stream switch event ports per shim tile for bandwidth monitoring.
   * It does not depend on setMetricsSettings() - only needs partition info and
   * SAVE_TIMESTAMPS locations.
   * 
   * @param outputPath Full path for the generated CT file
   * @param hwctx Hardware context handle for partition info access
   * @param opLocations Vector of op_loc from aiebu_assembler::get_op_locations
   * @param metricSet The metric set name (ddr_bandwidth, peak_read_bandwidth, etc.)
   * @param channel DMA channel (0 or 1) selected by the metric's channel suffix;
   *                only used by the detailed_ddr_*_bandwidth metric sets
   * @return true if CT file was generated successfully, false otherwise
   */
  bool generateBandwidthCT(const std::string& outputPath,
                           void* hwctx,
                           const std::vector<aiebu::aiebu_assembler::op_loc>& opLocations,
                           const std::string& metricSet = "ddr_bandwidth",
                           uint8_t channel = 0);

  /**
   * @brief Generate a self-contained CT file combining bandwidth and/or a
   *        core-tile metric set into per-UC begin blocks + counter reads.
   *
   * Either family can be enabled independently; when both are enabled the shim
   * bandwidth counters and the core-tile counters are emitted into the same CT
   * file.
   *
   * Each begin:ucN block holds the register writes for the columns that UC
   * owns, so every UC programs its own counters before its jprobes can fire.
   * A bare begin block runs only on uc0, which leaves the other UCs free to
   * read counters that are not configured yet.
   *
   * The selection is passed in rather than read back off the metadata because
   * a single hardware context can generate one CT per inference, each with a
   * different set of counters.
   *
   * @param outputPath Full path for the generated CT file
   * @param hwctx Hardware context handle for partition info access
   * @param opLocations Vector of op_loc from aiebu_assembler::get_op_locations
   * @param selection Metric sets and DMA channels for this one CT file.
   *                  Mem tile counters (output_channels_details,
   *                  mm2s_channels_details) are selection.memTileMetricSet
   *                  and selection.memTileChannel.
   * @param runs Kernel run pool, if the CT is generated for an XRT run.
   * @return true if CT file was generated successfully, false otherwise
   */
  bool generateCT(const std::string& outputPath,
                  void* hwctx,
                  const std::vector<aiebu::aiebu_assembler::op_loc>& opLocations,
                  const MetricSelection& selection,
                  const CTRunMetadata& runs = {});

  static bool updateRunMetadata(const std::string& outputPath, const CTRunMetadata& runs);

private:
  /**
   * @brief Read ASM file information from CSV file
   * @param csvPath Path to the CSV file (aie_profile_timestamps.csv)
   * @return Vector of ASMFileInfo structures with timestamps
   */
  std::vector<ASMFileInfo> readASMInfoFromCSV(const std::string& csvPath);

  /**
   * @brief Get all configured AIE counters from the database
   * @return Vector of CTCounterInfo for all counters
   */
  std::vector<CTCounterInfo> getConfiguredCounters();

  /**
   * @brief Filter counters by column range for a specific ASM file
   * @param allCounters All available counters
   * @param colStart Starting column (inclusive)
   * @param colEnd Ending column (inclusive)
   * @return Vector of CTCounterInfo within the column range
   */
  std::vector<CTCounterInfo> filterCountersByColumn(
      const std::vector<CTCounterInfo>& allCounters,
      int colStart, int colEnd);

  /**
   * @brief Calculate the register address for a counter
   * @param column Tile column
   * @param row Tile row
   * @param counterNumber Counter number within the tile
   * @param module Module type string ("aie", "aie_memory", "interface_tile", "memory_tile")
   * @return 64-bit register address
   */
  uint64_t calculateCounterAddress(uint8_t column, uint8_t row,
                                   uint8_t counterNumber,
                                   const std::string& module);

  /**
   * @brief Write the CT file content
   * @param asmFileInfoList Vector of ASMFileInfo with all parsed information
   * @param allCounters Vector of all CTCounterInfo for metadata
   * @param outputPath Full path for the output CT file
   * @return true if file was written successfully
   */
  bool writeCTFile(const std::vector<ASMFileInfo>& asmFileInfoList,
                   const std::vector<CTCounterInfo>& allCounters,
                   const std::string& outputPath);

  /**
   * @brief Format an address as a hex string
   * @param address The address to format
   * @return Formatted hex string (e.g., "0x0000037520")
   */
  std::string formatAddress(uint64_t address);

  /**
   * @brief Get base offset for a module type
   * @param module Module type string
   * @return Base offset for the module
   */
  uint64_t getModuleBaseOffset(const std::string& module);

  /**
   * @brief Check if metric set is a throughput metric
   * @param metricSet The metric set name
   * @return true if it's a throughput metric
   */
  bool isThroughputMetric(const std::string& metricSet);

  /**
   * @brief Get port direction for a throughput metric
   * @param metricSet The metric set name
   * @param payload The counter payload (encodes master/slave info)
   * @return "input" or "output" for throughput metrics, empty string otherwise
   */
  std::string getPortDirection(const std::string& metricSet, uint64_t payload);

  /**
   * @brief Get the shim tile columns the design occupies
   * @param hwctx Hardware context handle
   * @return Partition-relative columns designStartCol to the last column of the partition
   */
  std::vector<uint8_t> getShimTileColumns(void* hwctx);

  /**
   * @brief Generate stream switch port configuration for DMA channels per shim tile
   * @param column Shim tile column
   * @param metricSet The metric set name (ddr_bandwidth, peak_read_bandwidth, etc.)
   * @param channel DMA channel (0 or 1); only used by detailed_ddr_*_bandwidth sets
   * @return Vector of register writes to configure stream switch ports
   */
  std::vector<CTRegisterWrite> generateStreamSwitchPortConfig(uint8_t column,
      const std::string& metricSet = "ddr_bandwidth", uint8_t channel = 0);

  /**
   * @brief Generate performance counter configuration for 4 counters per shim tile
   * @param column Shim tile column
   * @param metricSet The metric set name (ddr_bandwidth, peak_read_bandwidth, etc.)
   * @param channel DMA channel (0 or 1); only used by detailed_ddr_*_bandwidth sets
   * @return Vector of register writes to configure performance counters
   */
  std::vector<CTRegisterWrite> generatePerfCounterConfig(uint8_t column,
      const std::string& metricSet = "ddr_bandwidth", uint8_t channel = 0);

  /**
   * @brief Get bandwidth counter configurations for a shim tile based on metric set
   * @param metricSet The metric set name (ddr_bandwidth, peak_read_bandwidth, etc.)
   * @param channel DMA channel (0 or 1); only used by detailed_ddr_*_bandwidth sets
   * @return Vector of BandwidthCounterConfig for the 4 counters
   */
  std::vector<BandwidthCounterConfig> getBandwidthCounterConfigs(
      const std::string& metricSet = "ddr_bandwidth", uint8_t channel = 0);

  /**
   * @brief Generate bandwidth counters for all shim tiles in the partition
   * @param shimColumns Vector of shim tile columns
   * @param metricSet The metric set name (ddr_bandwidth, peak_read_bandwidth, etc.)
   * @param channel DMA channel (0 or 1); only used by detailed_ddr_*_bandwidth sets
   * @return Vector of CTCounterInfo for all bandwidth counters
   */
  std::vector<CTCounterInfo> generateBandwidthCounters(const std::vector<uint8_t>& shimColumns,
      const std::string& metricSet = "ddr_bandwidth", uint8_t channel = 0);

  /**
   * @brief Build the ASM file/timestamp info list from op_locations
   * @param opLocations Vector of op_loc from aiebu_assembler::get_op_locations
   * @return Vector of ASMFileInfo (UC spans applied); empty if none found
   */
  std::vector<ASMFileInfo> buildAsmFileInfoList(
      const std::vector<aiebu::aiebu_assembler::op_loc>& opLocations);

  /**
   * @brief Append interface-tile bandwidth counters and begin-block writes
   * @param hwctx Hardware context handle for shim column discovery
   * @param metricSet Bandwidth metric set
   * @param channel DMA channel for detailed_ddr_*_bandwidth sets
   * @param counters [in,out] Accumulated counter list
   * @param beginWrites [in,out] Accumulated begin-block register writes
   * @return true if bandwidth config was appended
   */
  bool appendBandwidthConfig(void* hwctx, const std::string& metricSet, uint8_t channel,
      std::vector<CTCounterInfo>& counters, std::vector<CTRegisterWrite>& beginWrites,
      const std::map<uint8_t, std::vector<uint8_t>>* plioChannels = nullptr);

  /**
   * @brief Append PLIO SOUTH-port bandwidth counters and begin-block writes
   *
   * PLIO columns and south channels come from plip_info.json. A profile_runs
   * entry passes the columns it resolved; otherwise the shared metadata map
   * from the single-configuration form is used. They are not the partition
   * shim columns. Each selected south port gets running and
   * stalled event counts on counters 0 and 1 (start event == stop event).
   * Counter 2 counts clocks: begin arms its start on PL User Event 1 and
   * resets it once. Each pl_wts.json jprobe sets counter 0's event-value to
   * the next cumulative byte ceiling and sets counter 2's stop event to
   * PERF_CNT_0, then generates the user event. Counter 5 counts every clock
   * from the first port's Port Running event until Port TLAST.
   *
   * @param metricSet plio_read_bandwidth (slave south port)
   * @param counters [in,out] Accumulated counter list
   * @param beginWrites [in,out] Accumulated begin-block register writes
   * @return true if any PLIO bandwidth config was appended
   */
  bool appendPlioBandwidthConfig(const std::string& metricSet,
      std::vector<CTCounterInfo>& counters, std::vector<CTRegisterWrite>& beginWrites,
      const std::map<uint8_t, std::vector<uint8_t>>* plioChannels);

  // Build the PLIO counter configs for one shim column's south channels.
  // Counters 0 and 1 are the first port's running and stall counts.
  // Counter 2 is the clock counter.
  std::vector<BandwidthCounterConfig> getPlioBandwidthCounterConfigs(
      const std::vector<uint8_t>& channels);

  // Stream-switch event-port selection for the PLIO south ports (one slot per stream).
  std::vector<CTRegisterWrite> generatePlioStreamSwitchPortConfig(uint8_t column,
      const std::vector<BandwidthCounterConfig>& configs);

  // Perf control for PLIO read: running and stall event counts (start == stop),
  // and the clock counter's start event. Its stop event is written by the jprobe.
  std::vector<CTRegisterWrite> generatePlioPerfCounterConfig(uint8_t column,
      const std::vector<BandwidthCounterConfig>& configs);

  // Timestamp reads and PLIO clock-stop writes, one control program at a time.
  // The dtrace runtime follows jprobes only while their asm lines stay
  // ascending, so the two probe kinds are interleaved by line. A clock-stop
  // probe writes counter 0's event-value ceiling, points counter 2's stop at
  // PERF_CNT_0, then generates PL User Event 1. On a shared line it is emitted
  // before the timestamp read. A control program that reads a lock stall gate's
  // counter 2 gets one timestamp jprobe per line, each ending with the writes of
  // every gate it reads.
  void writePlioReadWindowProbes(std::ofstream& ctFile,
      const std::vector<ASMFileInfo>& asmFileInfoList);

  // Build the lock stall gate of the DMA tile at the given absolute core row from the
  // captures' running counts selected by field.
  LockStallGate buildLockStallGate(
      const std::vector<xdp::aie::dtrace::CoreDmaRunningCapture>& captures,
      uint64_t xdp::aie::dtrace::CoreDmaRunningCapture::* field,
      const std::string& dmaName, uint8_t row);

  // The lock stall gate of the core tile at tileAddress, or nullptr if it is not gated.
  const LockStallGate* findLockStallGate(uint64_t tileAddress) const;

  // The probe writes that follow the counter reads for one gate: reset core counter 2,
  // load the next PERF_CNT_2 threshold, and clear and re-arm the self-holding combo.
  void writeLockStallGateProbeWrites(std::ofstream& ctFile, const LockStallGate& gate,
                                     uint32_t line);

  // Warn about SAVE_TIMESTAMPS lines of a gate's control program that have no JSON
  // capture, and about JSON captures that match no such line.
  void reportLockStallGateLineMatch(const LockStallGate& gate, int ucNumber,
                                    const std::vector<uint32_t>& probeLines);

  /**
   * @brief Append the stall tile shared by compute_io_bound and detailed_compute_io_bound
   *
   * The first core row: total cycles and group stall on the core module, and the four
   * individual stalls on the memory module.
   *
   * @param metricSet Label for the counters (compute_io_bound or detailed_compute_io_bound)
   * @param counters [in,out] Accumulated counter list
   * @param beginWrites [in,out] Accumulated begin-block register writes
   */
  void appendComputeStallTileConfig(const std::string& metricSet,
      std::vector<CTCounterInfo>& counters, std::vector<CTRegisterWrite>& beginWrites);

  /**
   * @brief Append the compute_io_bound lock correlation tile, one core row above the first
   *
   * Pairs that tile's lock stall with S2MM channel 0 and 1 starvation on the memory module
   * and with their memory backpressure on the core module.
   *
   * @param metricSet Label for the counters
   * @param counters [in,out] Accumulated counter list
   * @param beginWrites [in,out] Accumulated begin-block register writes
   */
  void appendLockStarvationTileConfig(const std::string& metricSet,
      std::vector<CTCounterInfo>& counters, std::vector<CTRegisterWrite>& beginWrites);

  /**
   * @brief Append the detailed_compute_io_bound DMA tiles, one per watched DMA channel
   *
   * S2MM 0, S2MM 1 and MM2S 0 at core row offsets 1, 2 and 3, each gated by PERF_CNT_2
   * when core_dma_running_cycles.json is present. The caller ensures all of these rows
   * are core rows (AieDtraceMetadata::DETAILED_COMPUTE_IO_BOUND_CORE_ROWS); no tile is
   * skipped here.
   *
   * @param metricSet Label for the counters
   * @param counters [in,out] Accumulated counter list
   * @param beginWrites [in,out] Accumulated begin-block register writes
   */
  void appendDmaTilesConfig(const std::string& metricSet,
      std::vector<CTCounterInfo>& counters, std::vector<CTRegisterWrite>& beginWrites);

  /**
   * @brief Append memtile L2-L2 counters and begin-block writes from design points
   * @param hwctx Hardware context handle for partition column bounds
   * @param counters [in,out] Accumulated counter list
   * @param beginWrites [in,out] Accumulated begin-block register writes
   */
  void appendL2L2Config(void* hwctx,
      bool includeL2L2,
      std::vector<CTCounterInfo>& counters,
      std::vector<CTRegisterWrite>& beginWrites);

  /**
   * @brief Append memtile Group_Memory_Conflict counters (perf counter 4) for listed tiles
   * @param hwctx Hardware context handle for partition column bounds
   * @param counters [in,out] Accumulated counter list
   * @param beginWrites [in,out] Accumulated begin-block register writes
   */
  void appendMemoryConflictsConfig(void* hwctx,
      bool includeMemoryConflicts,
      std::vector<CTCounterInfo>& counters,
      std::vector<CTRegisterWrite>& beginWrites);

  /**
   * @brief Append the mem tile (L2) MM2S counters and begin-block writes
   *
   * Programs the first-row mem tile of every selected column with three counters
   * measuring one MM2S channel: memory starvation, stream backpressure, and the lock
   * stall that coincides with neither of them.
   *
   * @param hwctx Hardware context handle for partition column discovery
   * @param metricSet Mem tile metric set
   * @param channel MM2S channel (0-5) to monitor
   * @param columns Columns to program. Empty means every mem tile column in the partition.
   * @param counters [in,out] Accumulated counter list
   * @param beginWrites [in,out] Accumulated begin-block register writes
   * @return true if mem tile config was appended
   */
  bool appendMemTileConfig(void* hwctx, const std::string& metricSet, uint8_t channel,
      const std::vector<uint8_t>& columns,
      std::vector<CTCounterInfo>& counters, std::vector<CTRegisterWrite>& beginWrites);

  /**
   * @brief Absolute mem tile rows, from driver_config mem_row_start / mem_num_rows
   */
  std::vector<uint8_t> getMemTileRows();

  /**
   * @brief Point the DMA event selector at one MM2S channel
   *
   * Selector 0 of DMA_Event_Channel_Selection carries the channel, so every
   * DMA_MM2S_SEL0_* event on the tile refers to it. The register is written in full: the
   * fields this metric does not use have no other owner while it is running.
   *
   * @param column Partition-relative mem tile column
   * @param row Absolute mem tile row
   * @param channel MM2S channel (0-5)
   * @return Vector of register writes for the begin block
   */
  std::vector<CTRegisterWrite> generateMemTileChannelSelectConfig(uint8_t column,
      uint8_t row, uint8_t channel);

  /**
   * @brief Build the lock stall term that excludes starvation and backpressure
   *
   * COMBO0 ANDs the lock stall with itself, which is just the lock stall; COMBO1 ORs
   * the channel's starvation and backpressure; COMBO2 is COMBO0 AND NOT COMBO1. The
   * driver fixes that operand order (for XAIE_EVENT_COMBO2, Event1 is COMBO0 and Event2
   * is COMBO1) and COMBO2 consumes no input slots of its own. Every input is native to
   * the mem tile module, so unlike compute_io_bound no broadcast relay is needed.
   *
   * @param column Partition-relative mem tile column
   * @param row Absolute mem tile row
   * @return Vector of register writes for the begin block
   */
  std::vector<CTRegisterWrite> generateMemTileComboConfig(uint8_t column, uint8_t row);

  /**
   * @brief Zero the mem tile counters and point three of them at the metric's events
   *
   * Counters 0-2 take memory starvation, stream backpressure and the combo residual,
   * each with Start == Stop so it accumulates the cycles its event is asserted. The
   * remaining counters are left unprogrammed.
   *
   * @param column Partition-relative mem tile column
   * @param row Absolute mem tile row
   * @return Vector of register writes for the begin block
   */
  std::vector<CTRegisterWrite> generateMemTilePerfCounterConfig(uint8_t column, uint8_t row);

  /**
   * @brief Build the counter metadata for every mem tile being programmed
   * @param columns Partition-relative mem tile columns
   * @param rows Absolute mem tile rows
   * @param metricSet Mem tile metric set
   * @param channel MM2S channel being monitored
   * @return Vector of CTCounterInfo for all mem tile counters
   */
  std::vector<CTCounterInfo> generateMemTileCounters(const std::vector<uint8_t>& columns,
      const std::vector<uint8_t>& rows, const std::string& metricSet, uint8_t channel);

  /**
   * @brief Generate the core module config for the compute_io_bound lock correlation tile
   *
   * Drives the core's lock stall onto a broadcast channel and confines it to the tile, so
   * the memory module can combine it with its own DMA starvation events. Counters 2 and 3
   * then count the other half of the correlation locally: the lock stall ANDed with each
   * S2MM channel's memory backpressure, arriving from the memory module as broadcasts.
   * Both use Start == Stop so each accumulates the cycles its combo is asserted. This
   * module hosts the backpressure pair because the memory module's two combos are both
   * spent on the starvation pair.
   *
   * @param column Partition-relative core tile column
   * @param row Absolute core tile row
   * @return Vector of register writes for the begin block
   */
  std::vector<CTRegisterWrite> generateLockStarvationCoreConfig(uint8_t column, uint8_t row);

  /**
   * @brief Generate the memory module config for the compute_io_bound lock correlation tile
   *
   * Counters 0 and 1 count two combo events: the broadcast lock stall ANDed with S2MM
   * channel 0 starvation, and the same ANDed with S2MM channel 1 starvation. Each counter
   * uses Start == Stop so it accumulates the cycles its combo is asserted. Counters 2 and
   * 3 are left unprogrammed. This module also drives each S2MM channel's memory
   * backpressure onto a broadcast channel for the core module to pair with the same lock
   * stall.
   *
   * @param column Partition-relative core tile column
   * @param row Absolute core tile row
   * @return Vector of register writes for the begin block
   */
  std::vector<CTRegisterWrite> generateLockStarvationMemoryConfig(uint8_t column, uint8_t row);

  /**
   * @brief Generate the core module config for a detailed_compute_io_bound DMA tile
   *
   * Points stream switch monitor slot 0 at the spec's DMA port. Counter 2 counts the
   * cycles Port_Running_0 is asserted (Start == Stop). The lock stall is broadcast to the
   * memory module, blocked everywhere but east, the internal link to the memory module.
   * Only Performance_Control1 is written, as on the first tile, and with a mask that
   * covers only counter 2's fields, so counter 3 is left unprogrammed.
   *
   * When the tile has a LockStallGate in lockStallGates, the broadcast lock stall is
   * gated instead: counter 2's event value is loaded with the first PERF_CNT_2
   * threshold, and the core combos are set up as a hold (combo 0 = PERF_CNT_2 OR combo
   * 0) and a gate (combo 1 = lock stall AND NOT combo 0). Combo 1 is broadcast on the
   * lock stall channel, so it stays low from PERF_CNT_2 until a probe clears the hold.
   *
   * @param column Partition-relative core tile column
   * @param row Absolute core tile row
   * @param spec DMA channel watched by this tile
   * @return Vector of register writes for the begin block
   */
  std::vector<CTRegisterWrite> generateDmaTileCoreConfig(uint8_t column, uint8_t row,
                                                         const DmaTileSpec& spec);

  /**
   * @brief Generate the memory module config for a detailed_compute_io_bound DMA tile
   *
   * Counters 0 and 1 count combo 0 (broadcast lock stall AND the spec's event B) and
   * combo 1 (broadcast lock stall AND event D), each with Start == Stop. Counters 2 and
   * 3 are left unprogrammed: Performance_Control2 is not written.
   *
   * @param column Partition-relative core tile column
   * @param row Absolute core tile row
   * @param spec DMA channel watched by this tile
   * @return Vector of register writes for the begin block
   */
  std::vector<CTRegisterWrite> generateDmaTileMemoryConfig(uint8_t column, uint8_t row,
                                                           const DmaTileSpec& spec);

  /**
   * @brief Generate the core module config for the compute_io_bound tile
   *
   * Counters 2 and 3 count total execution cycles (PC_Range_2-3 over [0, PROG_MEM_END])
   * and group stall, each with Start == Stop so it accumulates the cycles its event is
   * asserted. Only Performance_Control1 is written, so counters 0 and 1 and their shared
   * Performance_Control0 are left untouched. Also drives the four individual stall events
   * onto broadcast channels and blocks them everywhere but east, the internal link to the
   * memory module.
   *
   * @param column Partition-relative core tile column
   * @param row Absolute core tile row
   * @return Vector of register writes for the begin block
   */
  std::vector<CTRegisterWrite> generateComputeCoreConfig(uint8_t column, uint8_t row);

  /**
   * @brief Generate the memory module config for the compute_io_bound tile
   *
   * Counters 0-3 count the memory, stream, cascade and lock stall events arriving from
   * the core module as broadcasts. The broadcast is blocked in all four directions:
   * blocking west does not stop the module observing the event locally, it only stops it
   * re-driving the signal back into the core module.
   *
   * @param column Partition-relative core tile column
   * @param row Absolute core tile row
   * @return Vector of register writes for the begin block
   */
  std::vector<CTRegisterWrite> generateComputeMemoryConfig(uint8_t column, uint8_t row);

  /**
   * @brief Append the broadcast block writes for a module's compute_io_bound channels
   *
   * Each direction is written at most once: its Set register takes the union of every
   * group that must not escape that way, and its Clr register the union of the groups
   * headed through it. Taking all the groups at once is what keeps a direction from being
   * written twice, which would otherwise leave the file relying on the Set/Clr registers
   * being write-1-to-set and write-1-to-clear to accumulate rather than replace.
   *
   * @param blockBase Module's Event_Broadcast_Block_South_Set offset
   * @param groups The channel groups this module carries
   * @param loc Human-readable location for the generated comments
   * @param writes [in,out] Accumulated begin-block register writes
   */
  void appendBroadcastBlockConfig(uint64_t blockBase,
      const std::vector<BroadcastChannelGroup>& groups, const std::string& loc,
      uint64_t tileAddress, std::vector<CTRegisterWrite>& writes);

  /**
   * @brief Partition-relative column of a tile register address
   * @param address Register address built as (col << columnShift) | (row << rowShift) + offset
   * @return Column the register belongs to
   */
  int columnOf(uint64_t address) const;

  /**
   * @brief Assign each begin-block write to the UC that owns its column
   *
   * A write goes to the first UC in asmFileInfoList whose [colStart, colEnd] holds its
   * column. Keying by ucNumber rather than by ASM file keeps aiebu's one-begin-per-UC
   * rule even when two control programs share a UC or their column ranges overlap.
   * The lowest UC always has an entry, since its begin block carries the counter
   * metadata. Writes outside every UC are dropped; their counters are never read either.
   *
   * @param writes Register writes for the whole partition, in emission order
   * @param asmFileInfoList ASM file info sorted by UC start column
   * @return Map of UC number to its register writes, in emission order
   */
  std::map<int, std::vector<CTRegisterWrite>> groupBeginWritesByUc(
      const std::vector<CTRegisterWrite>& writes,
      const std::vector<ASMFileInfo>& asmFileInfoList);

  /**
   * @brief Emit begin-block register writes as write_reg / mask_write_reg actions
   * @param ctFile Output CT file stream
   * @param writes Register writes for one begin block
   */
  void writeRegisterWrites(std::ofstream& ctFile, const std::vector<CTRegisterWrite>& writes);

  /**
   * @brief Emit the per-UC counter metadata as a commented JSON operation block
   * @param ctFile Output CT file stream
   * @param asmFileInfoList ASM file info with filtered counters
   */
  void writeCounterMetadata(std::ofstream& ctFile, const std::vector<ASMFileInfo>& asmFileInfoList);

  /**
   * @brief Write a self-contained counter CT file with per-UC begin-block register writes
   * @param asmFileInfoList Vector of ASMFileInfo with timestamps
   * @param allCounters Vector of all CTCounterInfo for metadata
   * @param beginWritesByUc Register writes for each UC's begin:ucN block
   * @param outputPath Full path for the output CT file
   * @return true if file was written successfully
   */
  bool writeCounterCTFile(const std::vector<ASMFileInfo>& asmFileInfoList,
                          const std::vector<CTCounterInfo>& allCounters,
                          const std::map<int, std::vector<CTRegisterWrite>>& beginWritesByUc,
                          const std::string& outputPath,
                          const CTRunMetadata& runs);

  std::vector<CTRegisterWrite> generateMemtilePerfCounterConfig(
      uint8_t column,
      const std::vector<aie::dtrace::L2L2CounterPoint>& counterPoints);

  /// Enable group conflict mask and program memtile perf counter 4 for event 111.
  /// bank 0-7 enables only that bank; ALL_MEMTILE_BANKS enables every bank.
  std::vector<CTRegisterWrite> generateMemtileConflictCounterConfig(
      uint8_t column, uint8_t row, uint8_t bank);

private:
  VPDatabase* db;
  std::shared_ptr<AieDtraceMetadata> metadata;
  uint64_t deviceId;

  // AIE configuration values
  uint8_t columnShift;
  uint8_t rowShift;
  uint8_t coreRowStart;       // Absolute row of the first AIE core row (aie_tile_row_start)
  uint8_t coreAvailableRows;  // Core rows from coreRowStart (AieDtraceMetadata::availableCoreRows)
  uint8_t partitionStartCol;  // Absolute start column of the hw_context partition
  // Partition-relative column the design starts at, from aie::dtrace::getDesignStartCol.
  // Columns left of it are neither programmed nor read.
  uint8_t designStartCol;
  std::vector<LockStallGate> lockStallGates;  // Set by appendDmaTilesConfig; read by the probe writer

  // Base offsets by module type
  static constexpr uint64_t CORE_MODULE_BASE_OFFSET   = 0x00037520;
  static constexpr uint64_t MEMORY_MODULE_BASE_OFFSET = 0x00011020;
  static constexpr uint64_t MEM_TILE_BASE_OFFSET      = 0x00091020;
  static constexpr uint64_t SHIM_TILE_BASE_OFFSET     = 0x00031020;

  // Stream switch and performance counter configuration offsets
  static constexpr uint64_t STREAM_SWITCH_EVENT_PORT_SEL_OFFSET = 0x0003FF00;
  static constexpr uint64_t MEM_TILE_PERF_CTRL0_OFFSET          = 0x00091000;
  static constexpr uint64_t MEM_TILE_PERF_CTRL1_OFFSET          = 0x00091004;
  static constexpr uint64_t MEM_TILE_PERF_CTRL3_OFFSET          = 0x0009100c; // ctr 5-4 start/stop
  static constexpr uint64_t MEM_TILE_EVENT_GROUP_MEMORY_CONFLICT_ENABLE = 0x00094514;
  static constexpr uint64_t PERF_CTRL_OFFSET = 0x00031000;

  static constexpr uint8_t PORT_RUNNING_0_MEM_TILE_EVENT = 80;  // PORT_RUNNING_N = 80 + 4*N
  static constexpr uint8_t PORT_STALLED_0_MEM_TILE_EVENT = 81;  // PORT_STALLED_N = 81 + 4*N
  static constexpr uint32_t MEM_TILE_GROUP_CONFLICT_ENABLE_MASK = 0x000000FFu;

  // Core (aie) module offsets for the compute_io_bound metric (aie2ps).
  // Performance_Control0 (0x00037500) is deliberately never written: it holds counter
  // 0's start/stop events, and the driver's ECC scrubbing owns core counter 0
  // (XAIE_ECC_PERFCOUNTER_ID in xaie_ecc.c). Counters programmed there did not stick.
  static constexpr uint64_t CM_PERF_CTRL1     = 0x00037504;  // Counters 2,3 start/stop events
  static constexpr uint64_t CM_PERF_COUNTER0  = 0x00037520;  // Counter 0 (Counter N at +4*N)
  static constexpr uint64_t CM_PERF_COUNTER2_EVENT_VALUE = 0x00037588;  // PERF_CNT_2 threshold
  static constexpr uint64_t CM_PC_EVENT0      = 0x00038020;  // PC_Event0 (1..3 at +4 each)
  static constexpr uint64_t CM_EVENT_GROUP_CORE_STALL_ENABLE = 0x00034508;
  static constexpr uint32_t PC_EVENT_VALID    = 0x80000000;  // PC_Event Valid bit (bit 31)
  static constexpr uint32_t PC_ADDRESS_MASK   = 0x00003FFF;  // PC_Address field (bits 13:0)
  static constexpr uint32_t PROG_MEM_END      = 0x00003FFF;  // End of 16KB program memory

  // Memory module offsets (aie2ps). The bundled aie-codegen register database only
  // describes two memory module counters, so these come from the aie2ps spec. All four
  // memory module counters are free on AIE tiles: ECC only claims the memory module
  // counter 0 of MEM tiles (_XAie_EccPerfCntConfigMemTile), not of AIE tiles.
  static constexpr uint64_t MM_PERF_CTRL0     = 0x00011000;  // Counters 0,1 start/stop events
  static constexpr uint64_t MM_PERF_CTRL2     = 0x0001100C;  // Counters 2,3 start/stop events
  static constexpr uint64_t MM_PERF_COUNTER0  = 0x00011020;  // Counter 0 (Counter N at +4*N)

  // Restrict Group_Core_Stall to the four stalls that are also counted individually,
  // dropping the reset value's debug/active/disable/ECC contributors.
  static constexpr uint32_t GROUP_CORE_STALL_MASK = 0x0000000F;

  // aie2ps core module events (xaie_events_aie2ps.h)
  static constexpr uint8_t  PC_RANGE_2_3_EVENT = 21;
  static constexpr uint8_t  GROUP_STALL_EVENT  = 22;
  static constexpr uint8_t  MEMORY_STALL_EVENT = 23;
  static constexpr uint8_t  STREAM_STALL_EVENT = 24;
  static constexpr uint8_t  CASCADE_STALL_EVENT = 25;
  static constexpr uint8_t  LOCK_STALL_EVENT   = 26;

  // Memory module event Broadcast_N is MEM_BROADCAST_0_EVENT + N, and likewise
  // CORE_BROADCAST_0_EVENT + N in the core module.
  static constexpr uint8_t  MEM_BROADCAST_0_EVENT  = 107;
  static constexpr uint8_t  CORE_BROADCAST_0_EVENT = 107;

  // Event_Broadcast0 registers (channel N at +4*N) and the broadcast block registers,
  // laid out as base + direction * BCAST_BLOCK_DIR_STRIDE with Set at +0 and Clr at +4.
  static constexpr uint64_t CM_EVENT_BROADCAST0    = 0x00034010;
  static constexpr uint64_t MM_EVENT_BROADCAST0    = 0x00014010;
  static constexpr uint64_t CM_BCAST_BLOCK_BASE    = 0x00034050;
  static constexpr uint64_t MM_BCAST_BLOCK_BASE    = 0x00014050;
  static constexpr uint64_t BCAST_BLOCK_DIR_STRIDE = 0x10;
  static constexpr uint64_t BCAST_BLOCK_CLR_OFFSET = 4;
  static constexpr int      BCAST_DIR_SOUTH = 0;
  static constexpr int      BCAST_DIR_WEST  = 1;
  static constexpr int      BCAST_DIR_NORTH = 2;
  static constexpr int      BCAST_DIR_EAST  = 3;
  static constexpr int      BCAST_NUM_DIRS  = 4;

  // Broadcast channels carrying the four individual stall events to the memory module.
  // Channels 0-2 are reserved by the driver for error/UC/user events, and channel 6 by
  // ECC; the FAL resource manager hands out low ids, so these count down from the top.
  static constexpr uint8_t  STREAM_STALL_BCAST_CHANNEL  = 15;
  static constexpr uint8_t  CASCADE_STALL_BCAST_CHANNEL = 14;
  static constexpr uint8_t  LOCK_STALL_BCAST_CHANNEL    = 13;
  static constexpr uint8_t  MEMORY_STALL_BCAST_CHANNEL  = 12;

  // Broadcast channels carrying the two S2MM memory backpressure events the other way,
  // from the memory module to the core module, on the compute_io_bound lock correlation
  // tile. They continue the block above so this metric owns a contiguous 10-15, clear of
  // the driver's channels and of the fixed 6-9 the aie_trace windowed-trace and
  // core-to-memory networks use.
  static constexpr uint8_t  S2MM_BP_CH0_BCAST_CHANNEL = 11;
  static constexpr uint8_t  S2MM_BP_CH1_BCAST_CHANNEL = 10;

  // The two directions are blocked independently, so each carries its own channel mask.
  static constexpr uint32_t STALL_BCAST_CHANNELS =
      (1u << STREAM_STALL_BCAST_CHANNEL) | (1u << CASCADE_STALL_BCAST_CHANNEL)
    | (1u << LOCK_STALL_BCAST_CHANNEL)   | (1u << MEMORY_STALL_BCAST_CHANNEL);
  static constexpr uint32_t S2MM_BP_BCAST_CHANNELS =
      (1u << S2MM_BP_CH0_BCAST_CHANNEL) | (1u << S2MM_BP_CH1_BCAST_CHANNEL);

  static_assert((STALL_BCAST_CHANNELS >> LOCK_STALL_BCAST_CHANNEL) & 1u,
                "LOCK_STALL_BCAST_CHANNEL must be blocked with the stall channels");
  static_assert((STALL_BCAST_CHANNELS & S2MM_BP_BCAST_CHANNELS) == 0,
                "the backpressure channels are blocked apart from the stall channels");

  // The first compute_io_bound tile is in designStartCol and uses core module counters
  // 2 and 3 for total execution cycles and group stall, memory module counters 0-3 for
  // the four individual stalls arriving as broadcasts. Only registers this metric fully
  // owns are written, so no counter shares a control register with another owner.
  //
  // compute_io_bound also programs a second tile, one core row above the first, which
  // pairs the core's lock stall with each S2MM channel's starvation on its memory module
  // counters, and with each channel's memory backpressure on its core module counters.
  // Channel 0 carries the IFM and channel 1 the weights, so the counters say which input
  // the core was waiting on, and whether that input was late from the stream (starvation)
  // or arrived but could not be written into local memory (backpressure).
  static constexpr uint8_t LOCK_STARVATION_ROW_OFFSET = 1;

  // detailed_compute_io_bound instead programs one tile per watched DMA channel in the
  // core rows above the first (S2MM 0, S2MM 1 and MM2S 0 at row offsets 1, 2 and 3). Each
  // pairs its core's lock stall with two of that channel's DMA events, and measures the
  // channel's Port_Running cycles. When core_dma_running_cycles.json is present, all three
  // tiles pair a gated lock stall instead, and their counter 2 is reset at every probe.

  // aie2ps memory module DMA events (xaie_events_aie2ps.h), channel N at base + N.
  static constexpr uint8_t MEM_DMA_S2MM_0_STREAM_STARVATION_EVENT   = 35;
  static constexpr uint8_t MEM_DMA_S2MM_1_STREAM_STARVATION_EVENT   = 36;
  static constexpr uint8_t MEM_DMA_MM2S_0_STREAM_BACKPRESSURE_EVENT = 37;
  static constexpr uint8_t MEM_DMA_S2MM_0_MEMORY_BACKPRESSURE_EVENT = 39;
  static constexpr uint8_t MEM_DMA_S2MM_1_MEMORY_BACKPRESSURE_EVENT = 40;
  static constexpr uint8_t MEM_DMA_MM2S_0_MEMORY_STARVATION_EVENT   = 41;

  // aie2ps core stream switch ports: DMA S2MM N is master port 1 + N, DMA MM2S N is
  // slave port 1 + N. Event_Port_Selection slot 0 is [4:0] port id, bit 5 master.
  static constexpr uint8_t  CORE_DMA_S2MM_0_PORT = 1;
  static constexpr uint8_t  CORE_DMA_S2MM_1_PORT = 2;
  static constexpr uint8_t  CORE_DMA_MM2S_0_PORT = 1;
  static constexpr uint32_t PORT_SEL_SLOT0_MASK  = 0x0000003F;
  static constexpr uint32_t PORT_SEL_MASTER_BIT  = 0x00000020;

  // aie2ps core module event for monitor slot 0.
  static constexpr uint8_t  CORE_PORT_RUNNING_0_EVENT = 75;

  // Performance_Control1 fields for core module counter 2 only.
  static constexpr uint32_t CM_PERF_CTRL1_CTR2_MASK = 0x00007F7F;

  // Gated lock stall on the DMA tiles. Core combo 0 = PERF_CNT_2 OR combo 0
  // itself, so once PERF_CNT_2 fires it holds high until B is cleared. Core combo 1 =
  // lock stall AND NOT combo 0, and that is what is broadcast in place of the raw lock
  // stall. The hold relies on combo outputs being registered, which is not confirmed on
  // hardware.
  static constexpr uint8_t  CORE_PERF_CNT_2_EVENT    = 7;
  static constexpr uint8_t  CORE_COMBO_EVENT_0_EVENT = 9;
  static constexpr uint8_t  CORE_COMBO_EVENT_1_EVENT = 10;
  static constexpr uint32_t LOCK_STALL_GATE_EVENT_VALUE_NONE = 0xFFFFFFFF;

  // Combo_Event_Inputs packs four 7-bit event ids: A at 0, B at 8, C at 16, D at 24.
  // Combo_Event_Control holds one 2-bit op per combo, 8 bits apart, and 0 selects AND
  // (XAIE_EVENT_COMBO_E1_AND_E2). Combo 0 is A op B and combo 1 is C op D, so a module
  // has only two independent pairs: combo 2 just recombines those two results.
  static constexpr uint64_t MM_COMBO_EVENT_INPUTS  = 0x00014400;
  static constexpr uint64_t MM_COMBO_EVENT_CONTROL = 0x00014404;
  static constexpr uint64_t CM_COMBO_EVENT_INPUTS  = 0x00034400;
  static constexpr uint64_t CM_COMBO_EVENT_CONTROL = 0x00034404;
  static constexpr uint32_t COMBO_AND = 0;
  static constexpr uint8_t  MEM_COMBO_EVENT_0_EVENT  = 7;
  static constexpr uint8_t  MEM_COMBO_EVENT_1_EVENT  = 8;

  // Mem tile (L2) offsets (aie2ps). The bundled aie-codegen register database reports
  // MaxCounterVal = 4 for the mem tile module, which is stale against the spec: there
  // are six counters, with 4 and 5 controlled by Performance_Control3. Note the layout
  // differs from the shim module, where counters 2 and 3 sit at +0xC from the control
  // base; on a mem tile +0xC is counters 4 and 5.
  static constexpr uint64_t MT_PERF_CTRL0    = 0x00091000;  // Counters 0,1 start/stop
  static constexpr uint64_t MT_PERF_CTRL1    = 0x00091004;  // Counters 2,3 start/stop
  static constexpr uint64_t MT_PERF_COUNTER0 = 0x00091020;  // Counter 0 (Counter N at +4*N)
  static constexpr uint8_t  MT_NUM_PERF_COUNTERS = 3;

  static constexpr uint64_t MT_COMBO_EVENT_INPUTS    = 0x00094400;
  static constexpr uint64_t MT_COMBO_EVENT_CONTROL   = 0x00094404;
  static constexpr uint64_t MT_DMA_EVENT_CHANNEL_SEL = 0x000A06A0;

  // MM2S_SEL0 channel field of DMA_Event_Channel_Selection (3 bits at [18:16]). Only
  // selector 0 is used, so the S2MM and SEL1 fields are written as zero.
  static constexpr unsigned MT_DMA_CHANNEL_SEL_MM2S_SEL0_SHIFT = 16;

  // aie2ps mem tile events (xaie_events_aie2ps.h). The lock stall is never counted on its
  // own; it is only a combo input, which is why it has no counter of its own below.
  static constexpr uint8_t MT_COMBO_EVENT_2_EVENT                    = 11;
  static constexpr uint8_t MT_DMA_MM2S_SEL0_STALLED_LOCK_EVENT       = 35;
  static constexpr uint8_t MT_DMA_MM2S_SEL0_STREAM_BACKPRESSURE_EVENT = 39;
  static constexpr uint8_t MT_DMA_MM2S_SEL0_MEMORY_STARVATION_EVENT  = 43;

  // XAie_EventComboOps: AND is 0 (COMBO_AND above), E1 AND NOT E2 is 1, OR is 2.
  static constexpr uint32_t COMBO_AND_NOT_E2 = 1;
  static constexpr uint32_t COMBO_OR         = 2;

  // Lock stall gate core combos: A = PERF_CNT_2, B = combo 0, C = lock stall, D = combo
  // 0, with combo 0 = A OR B and combo 1 = C AND NOT D. Writing B = NONE (0) clears the
  // hold; writing it back re-arms it.
  static constexpr uint32_t LOCK_STALL_GATE_COMBO_INPUTS_CLEARED =
      static_cast<uint32_t>(CORE_PERF_CNT_2_EVENT)
    | (static_cast<uint32_t>(LOCK_STALL_EVENT) << 16)
    | (static_cast<uint32_t>(CORE_COMBO_EVENT_0_EVENT) << 24);
  static constexpr uint32_t LOCK_STALL_GATE_COMBO_INPUTS_ARMED =
      LOCK_STALL_GATE_COMBO_INPUTS_CLEARED
    | (static_cast<uint32_t>(CORE_COMBO_EVENT_0_EVENT) << 8);
  static constexpr uint32_t LOCK_STALL_GATE_COMBO_CONTROL =
      COMBO_OR | (COMBO_AND_NOT_E2 << 8);
  static_assert(LOCK_STALL_GATE_COMBO_INPUTS_CLEARED == 0x091A0007,
                "lock stall gate combo inputs");
  static_assert(LOCK_STALL_GATE_COMBO_INPUTS_ARMED == 0x091A0907,
                "lock stall gate combo inputs");
  static_assert(LOCK_STALL_GATE_COMBO_CONTROL == 0x00000102, "lock stall gate combo control");

  // Bandwidth monitoring constants
  static constexpr uint8_t NUM_BANDWIDTH_COUNTERS = 4;
  static constexpr uint8_t SHIM_ROW = 0;
  static constexpr uint8_t PORTS_PER_REGISTER = 4;

  // First shim performance counter value register (counters at +4 up to counter 5).
  static constexpr uint64_t PERF_COUNTER0_OFFSET = 0x00031020;
  static constexpr uint8_t  NUM_SHIM_PERF_COUNTERS = 6;

  // PLIO read: running and stalled per south port, start event == stop event.
  // The first port uses counters 0 and 1. Counter 2 counts clocks from PL User
  // Event 1 until the running counter reaches the current byte ceiling. A
  // second port uses counters 3 and 4. Counter 5 counts every clock the first
  // port is mid-transfer (first Port Running through Port TLAST, including the
  // stall and idle cycles in between). That "transfer in progress" state is a
  // combo-event latch (see the PL combo constants below) which counter 5 counts
  // in event mode, so its value ticks live and can be read at any probe.
  static constexpr uint8_t PLIO_COUNTERS_PER_STREAM = 2;
  static constexpr uint8_t MAX_PLIO_STREAM_PORTS = 2;
  static constexpr uint8_t PLIO_CLOCK_COUNTER = 2;
  static constexpr uint8_t PLIO_RUNNING_TLAST_COUNTER = 5;

  // AIE2PS shim/PL module combo-event block. Same tile-relative offsets as the core
  // module combo block (0x34400/0x34404), but the PL module's four event-select fields
  // are 8 bits each, so the >127 stream-switch port events fit. COMBO_EVENT_2 is the
  // final combo output (shim event 9: combo_event_0=7, _1=8, _2=9). It is fed back into
  // input B to form the self-holding "transfer in progress" latch that counter 5 counts.
  static constexpr uint64_t PL_COMBO_EVENT_INPUTS  = 0x00034400;
  static constexpr uint64_t PL_COMBO_EVENT_CONTROL = 0x00034404;
  static constexpr uint8_t  SHIM_COMBO_EVENT_2_EVENT = 9;

  // AIE2PS shim PL module. Event generate is what XAie_EventGenerate writes
  // for XAIE_PL_MOD (XAIE2PSGBL_PL_MODULE_EVENT_GENERATE). The value is
  // XAIE2PS_EVENTS_PL_USER_EVENT_1. Counter 0's event-value register
  // (XAIE2PSGBL_PL_MODULE_PERFORMANCE_COUNTER0_EVENT_VALUE) generates
  // XAIE2PS_EVENTS_PL_PERF_CNT_0 when the running count reaches it. That event
  // is counter 2's stop. Performance_Ctrl2 holds counter 2's start and stop
  // in bits [7:0] and [15:8]; counter 3 occupies the upper half.
  static constexpr uint64_t PL_EVENT_GENERATE_OFFSET = 0x00034008;
  static constexpr uint32_t PL_USER_EVENT_1 = 183;
  static constexpr uint32_t PL_PERF_CNT_0 = 5;
  static constexpr uint64_t PL_PERF_COUNTER0_EVENT_VALUE_OFFSET = 0x00031080;
  static constexpr uint64_t PL_PERF_CTRL2_OFFSET = 0x0003100C;
  static constexpr uint32_t PL_COUNTER2_STOP_MASK = 0x0000FF00;

  // Output filename
  static constexpr const char* CT_OUTPUT_FILENAME = "aie_profile.ct";
};

} // namespace xdp

#endif // AIE_DTRACE_CT_WRITER_H

