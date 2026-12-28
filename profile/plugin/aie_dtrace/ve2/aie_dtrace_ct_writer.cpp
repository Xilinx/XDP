// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Advanced Micro Devices, Inc. All rights reserved

#define XDP_PLUGIN_SOURCE

#include "xdp/profile/plugin/aie_dtrace/ve2/aie_dtrace_ct_writer.h"
#include "xdp/profile/plugin/aie_dtrace/aie_dtrace_metadata.h"
#include "xdp/profile/plugin/aie_dtrace/util/aie_dtrace_util.h"
#include "xdp/profile/database/database.h"
#include "xdp/profile/database/static_info/aie_constructs.h"
#include "xdp/profile/database/static_info/aie_util.h"

#include "core/common/message.h"
#include "xdp/profile/plugin/vp_base/profiling_runtime_config.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <numeric>
#include <regex>
#include <set>
#include <sstream>
#include <string_view>
#include <vector>

#include <boost/property_tree/ptree.hpp>

namespace xdp {

namespace {

constexpr std::string_view runMetadataBegin = "# RUN_METADATA_BEGIN\n";
constexpr std::string_view runMetadataEnd = "# RUN_METADATA_END\n";

std::string
formatRunMetadata(const CTRunMetadata& runs)
{
  std::string block{runMetadataBegin};
  block += "# {\"run_ids\":[";
  const char* separator = "";
  for (auto id : runs.runIds) {
    block += separator;
    block += std::to_string(id);
    separator = ",";
  }
  block += "],\"elf_uuid\":";
  block += runs.elfUuid.empty() ? "null" : "\"" + runs.elfUuid + "\"";
  block += "}\n";
  block += runMetadataEnd;
  return block;
}

// detailed_ddr_read_bandwidth / detailed_ddr_write_bandwidth program 4 shim
// performance counters with direct NoC0 DMA events (task/lock/starvation/
// backpressure) for a single DMA channel, instead of stream-switch port events.
bool
isDetailedBandwidth(const std::string& metricSet)
{
  return (metricSet == "detailed_ddr_read_bandwidth") ||
         (metricSet == "detailed_ddr_write_bandwidth");
}

// Order UCs by aiebu min column; each UC's width is [colStart, nextUcStart - 1] (last UC ends at opLocMaxCol).
void
applyUcSpansFromOpLoc(std::vector<ASMFileInfo>& asmFileInfoList)
{
  if (asmFileInfoList.empty())
    return;

  std::sort(asmFileInfoList.begin(), asmFileInfoList.end(),
            [](const ASMFileInfo& a, const ASMFileInfo& b) {
              if (a.opLocMinCol != b.opLocMinCol)
                return a.opLocMinCol < b.opLocMinCol;
              return a.filename < b.filename;
            });

  const size_t n = asmFileInfoList.size();
  for (size_t i = 0; i < n; ++i) {
    auto& af = asmFileInfoList[i];
    af.colStart = static_cast<int>(af.opLocMinCol);
    af.ucNumber = af.colStart;
    if (i + 1 < n) {
      const int nextStart = static_cast<int>(asmFileInfoList[i + 1].opLocMinCol);
      af.colEnd = nextStart - 1;
      if (af.colEnd < af.colStart)
        af.colEnd = static_cast<int>(af.opLocMaxCol);
    } else {
      af.colEnd = static_cast<int>(af.opLocMaxCol);
    }
  }
}

// Last UC spans through the rightmost column that has a configured counter (op_loc may only
// list columns where SAVE_TIMESTAMPS appears, so colEnd would otherwise stop at opLocMaxCol).
void
extendLastUcToMaxConfiguredColumn(std::vector<ASMFileInfo>& asmFileInfoList,
                                  const std::vector<CTCounterInfo>& allCounters)
{
  if (asmFileInfoList.empty() || allCounters.empty())
    return;

  int maxCfgCol = -1;
  for (const auto& c : allCounters)
    maxCfgCol = std::max(maxCfgCol, static_cast<int>(c.column));
  if (maxCfgCol < 0)
    return;

  auto& last = asmFileInfoList.back();
  if (maxCfgCol >= last.colStart)
    last.colEnd = std::max(last.colEnd, maxCfgCol);
}

// Settings that list columns can name ones left of the design. Those are skipped, and
// one message lists them so the setting can be corrected.
void
warnColumnsLeftOfDesign(const std::string& setting, std::vector<uint8_t> columns,
                        uint8_t designStartCol)
{
  if (columns.empty())
    return;

  std::sort(columns.begin(), columns.end());
  columns.erase(std::unique(columns.begin(), columns.end()), columns.end());

  std::stringstream msg;
  msg << "AIE dtrace: " << setting << " names column" << (columns.size() > 1 ? "s" : "");
  const char* sep = " ";
  for (const auto column : columns) {
    msg << sep << static_cast<int>(column);
    sep = ", ";
  }
  msg << ", left of the design's first column " << static_cast<int>(designStartCol)
      << ". Skipping " << (columns.size() > 1 ? "them" : "it") << ".";
  xrt_core::message::send(xrt_core::message::severity_level::warning, "XRT", msg.str());
}

} // namespace

using severity_level = xrt_core::message::severity_level;
namespace fs = std::filesystem;

AieDtraceCTWriter::AieDtraceCTWriter(VPDatabase* database,
                                       std::shared_ptr<AieDtraceMetadata> metadata,
                                       uint64_t deviceId,
                                       uint8_t startCol,
                                       uint8_t designStart)
    : db(database)
    , metadata(metadata)
    , deviceId(deviceId)
    , columnShift(0)
    , rowShift(0)
    , coreRowStart(0)
    , coreAvailableRows(0)
    , partitionStartCol(startCol)
    , designStartCol(designStart)
{
  auto config = metadata->getAIEConfigMetadata();
  columnShift = config.column_shift;
  rowShift = config.row_shift;
  coreRowStart = config.aie_tile_row_start;
  coreAvailableRows = AieDtraceMetadata::availableCoreRows(config);
}

bool AieDtraceCTWriter::generate()
{
  return generate((fs::current_path() / CT_OUTPUT_FILENAME).string());
}

bool AieDtraceCTWriter::generate(const std::string& outputPath,
    const std::vector<aiebu::aiebu_assembler::op_loc>& opLocations)
{
  if (opLocations.empty())
    return false;

  // Convert op_loc data to ASMFileInfo structures
  std::vector<ASMFileInfo> asmFileInfoList;
  std::regex filenamePattern(R"(aie_runtime_control(\d+)?\.asm)");

  for (const auto& loc : opLocations) {
    for (const auto& li : loc.line_info) {
      if (li.entries.empty())
        continue;

      // Use the filename from the first entry of this column group
      const auto& fname = li.entries.front().second;
      std::smatch match;
      if (!std::regex_search(fname, match, filenamePattern))
        continue;

      // Check if we already have an ASMFileInfo for this filename
      auto it = std::find_if(asmFileInfoList.begin(), asmFileInfoList.end(),
          [&fname](const ASMFileInfo& a) { return a.filename == fname; });

      if (it == asmFileInfoList.end()) {
        ASMFileInfo info;
        info.filename = fname;
        info.asmId = match[1].matched ? std::stoi(match[1].str()) : 0;
        info.opLocMinCol = li.col;
        info.opLocMaxCol = li.col;
        asmFileInfoList.push_back(info);
        it = asmFileInfoList.end() - 1;
      } else {
        it->opLocMinCol = std::min(it->opLocMinCol, li.col);
        it->opLocMaxCol = std::max(it->opLocMaxCol, li.col);
      }

      for (const auto& entry : li.entries) {
        SaveTimestampInfo ts;
        ts.lineNumber = entry.first;
        ts.optionalIndex = -1;
        it->timestamps.push_back(ts);
      }
    }
  }

  if (asmFileInfoList.empty())
    return false;

  applyUcSpansFromOpLoc(asmFileInfoList);

  auto allCounters = getConfiguredCounters();
  if (allCounters.empty())
    return false;

  extendLastUcToMaxConfiguredColumn(asmFileInfoList, allCounters);

  for (auto& asmFileInfo : asmFileInfoList) {
    asmFileInfo.counters = filterCountersByColumn(allCounters,
                                               asmFileInfo.colStart, asmFileInfo.colEnd);
  }

  return writeCTFile(asmFileInfoList, allCounters, outputPath);
}

bool AieDtraceCTWriter::generate(const std::string& outputPath)
{
  std::string csvPath = (fs::current_path() / "aie_profile_timestamps.csv").string();
  auto asmFileInfoList = readASMInfoFromCSV(csvPath);
  if (asmFileInfoList.empty()) {
    xrt_core::message::send(severity_level::debug, "XRT",
        "No ASM file information found in CSV. CT file will not be generated.");
    return false;
  }

  auto allCounters = getConfiguredCounters();
  if (allCounters.empty()) {
    xrt_core::message::send(severity_level::debug, "XRT",
        "No AIE counters configured. CT file will not be generated.");
    return false;
  }

  extendLastUcToMaxConfiguredColumn(asmFileInfoList, allCounters);

  bool hasTimestamps = false;
  for (auto& asmFileInfo : asmFileInfoList) {
    if (!asmFileInfo.timestamps.empty())
      hasTimestamps = true;

    asmFileInfo.counters = filterCountersByColumn(allCounters, 
                                               asmFileInfo.colStart, 
                                               asmFileInfo.colEnd);
  }

  if (!hasTimestamps) {
    xrt_core::message::send(severity_level::debug, "XRT",
        "No SAVE_TIMESTAMPS instructions found in CSV. CT file will not be generated.");
    return false;
  }

  return writeCTFile(asmFileInfoList, allCounters, outputPath);
}

std::vector<ASMFileInfo> AieDtraceCTWriter::readASMInfoFromCSV(const std::string& csvPath)
{
  std::vector<ASMFileInfo> asmFileInfoList;

  std::ifstream csvFile(csvPath);
  if (!csvFile.is_open()) {
    std::stringstream msg;
    msg << "Unable to open CSV file: " << csvPath << ". Please run parse_aie_runtime_to_csv.py first.";
    xrt_core::message::send(severity_level::warning, "XRT", msg.str());
    return asmFileInfoList;
  }

  std::string line;
  bool isHeader = true;
  int lineNum = 0;
  
  // Regex pattern to extract ASM ID from filename
  std::regex filenamePattern(R"(aie_runtime_control(\d+)?\.asm)");

  try {
    while (std::getline(csvFile, line)) {
      lineNum++;
      
      // Skip header
      if (isHeader) {
        isHeader = false;
        continue;
      }

      // Skip empty lines
      if (line.empty())
        continue;

      // Parse CSV line: filepath,filename,line_numbers
      // line_numbers is comma-separated like "6,8,293,439,..."
      std::vector<std::string> fields;
      std::string field;
      bool inQuote = false;
      
      for (char c : line) {
        if (c == '"') {
          inQuote = !inQuote;
        } else if (c == ',' && !inQuote) {
          fields.push_back(field);
          field.clear();
        } else {
          field += c;
        }
      }
      fields.push_back(field);  // Add last field

      // Need exactly 3 fields
      if (fields.size() != 3) {
        std::stringstream msg;
        msg << "Invalid CSV format at line " << lineNum << ": expected 3 fields, got " << fields.size();
        xrt_core::message::send(severity_level::warning, "XRT", msg.str());
        continue;
      }

      ASMFileInfo info;
      info.filename = fields[1];  // filename column
      
      // Extract ASM ID from filename
      std::smatch match;
      if (std::regex_search(info.filename, match, filenamePattern)) {
        info.asmId = match[1].matched ? std::stoi(match[1].str()) : 0;
        info.ucNumber = 4 * info.asmId;
        info.colStart = info.asmId * 4;
        info.colEnd = info.colStart + 3;
      } else {
        std::stringstream msg;
        msg << "Unable to extract ASM ID from filename: " << info.filename;
        xrt_core::message::send(severity_level::warning, "XRT", msg.str());
        continue;
      }

      // Parse line numbers (comma-separated string)
      std::string lineNumbersStr = fields[2];
      std::stringstream ss(lineNumbersStr);
      std::string lineNumStr;
      
      while (std::getline(ss, lineNumStr, ',')) {
        if (!lineNumStr.empty()) {
          try {
            SaveTimestampInfo ts;
            ts.lineNumber = std::stoi(lineNumStr);
            ts.optionalIndex = -1;  // Not used in simplified format
            info.timestamps.push_back(ts);
          } catch (const std::exception& e) {
            std::stringstream msg;
            msg << "Error parsing line number '" << lineNumStr << "' in " << info.filename;
            xrt_core::message::send(severity_level::warning, "XRT", msg.str());
          }
        }
      }

      asmFileInfoList.push_back(info);

      std::stringstream msg;
      msg << "Loaded " << info.filename << " (id=" << info.asmId 
          << ", uc=" << info.ucNumber << ", columns " << info.colStart 
          << "-" << info.colEnd << ", " << info.timestamps.size() << " timestamps)";
      xrt_core::message::send(severity_level::debug, "XRT", msg.str());
    }
  }
  catch (const std::exception& e) {
    std::stringstream msg;
    msg << "Error parsing CSV at line " << lineNum << ": " << e.what();
    xrt_core::message::send(severity_level::warning, "XRT", msg.str());
  }

  csvFile.close();

  // Sort by UC start column for consistent output
  std::sort(asmFileInfoList.begin(), asmFileInfoList.end(), 
            [](const ASMFileInfo& a, const ASMFileInfo& b) {
              if (a.colStart != b.colStart)
                return a.colStart < b.colStart;
              return a.filename < b.filename;
            });

  std::stringstream msg;
  msg << "Loaded " << asmFileInfoList.size() << " ASM files from CSV with "
      << std::accumulate(asmFileInfoList.begin(), asmFileInfoList.end(), 0,
                        [](int sum, const ASMFileInfo& info) { 
                          return sum + info.timestamps.size(); 
                        })
      << " total SAVE_TIMESTAMPS";
  xrt_core::message::send(severity_level::info, "XRT", msg.str());

  return asmFileInfoList;
}

std::vector<CTCounterInfo> AieDtraceCTWriter::getConfiguredCounters()
{
  std::vector<CTCounterInfo> counters;

  // Get profile configuration directly from metadata to lookup metric sets for each tile
  // Note: We get it from metadata because the profile config might not be saved to database yet
  auto profileConfigPtr = metadata->createAIEProfileConfig();
  const AIEProfileFinalConfig* profileConfig = profileConfigPtr.get();

  uint64_t numCounters = db->getStaticInfo().getNumAIECounter(deviceId);
  
  for (uint64_t i = 0; i < numCounters; i++) {
    AIECounter* aieCounter = db->getStaticInfo().getAIECounter(deviceId, i);
    if (!aieCounter)
      continue;

    CTCounterInfo info;
    info.column = aieCounter->column;
    info.row = aieCounter->row;
    info.counterNumber = aieCounter->counterNumber;
    info.channel = 0;  // Default; overwritten for bandwidth metrics
    info.module = aieCounter->module;
    info.address = calculateCounterAddress(info.column, info.row, 
                                            info.counterNumber, info.module);

    // Lookup metric set for this counter's tile from profile configuration
    info.metricSet = "";
    if (profileConfig) {
      tile_type targetTile;
      targetTile.col = aieCounter->column;
      targetTile.row = aieCounter->row;
      
      // Search through all module configurations for this tile
      for (const auto& moduleMetrics : profileConfig->configMetrics) {
        for (const auto& tileMetric : moduleMetrics) {
          if (tileMetric.first.col == targetTile.col && 
              tileMetric.first.row == targetTile.row) {
            info.metricSet = tileMetric.second;
            break;
          }
        }
        if (!info.metricSet.empty())
          break;
      }
    }

    // Get port direction for throughput metrics
    if (isThroughputMetric(info.metricSet)) {
      info.portDirection = getPortDirection(info.metricSet, aieCounter->payload);
    } else {
      info.portDirection = "";
    }

    counters.push_back(info);
  }

  std::stringstream msg;
  msg << "Retrieved " << counters.size() << " configured AIE counters";
  xrt_core::message::send(severity_level::debug, "XRT", msg.str());

  return counters;
}

std::vector<CTCounterInfo> AieDtraceCTWriter::filterCountersByColumn(
    const std::vector<CTCounterInfo>& allCounters,
    int colStart, int colEnd)
{
  std::vector<CTCounterInfo> filtered;

  for (const auto& counter : allCounters) {
    if (counter.column >= colStart && counter.column <= colEnd) {
      filtered.push_back(counter);
    }
  }

  return filtered;
}

int AieDtraceCTWriter::columnOf(uint64_t address) const
{
  return static_cast<int>(address >> columnShift);
}

std::map<int, std::vector<CTRegisterWrite>> AieDtraceCTWriter::groupBeginWritesByUc(
    const std::vector<CTRegisterWrite>& writes,
    const std::vector<ASMFileInfo>& asmFileInfoList)
{
  std::map<int, std::vector<CTRegisterWrite>> byUc;
  if (asmFileInfoList.empty())
    return byUc;

  byUc.emplace(asmFileInfoList.front().ucNumber, std::vector<CTRegisterWrite>{});

  size_t unassigned = 0;
  for (const auto& write : writes) {
    const int column = columnOf(write.address);
    auto owner = std::find_if(asmFileInfoList.begin(), asmFileInfoList.end(),
        [column](const ASMFileInfo& a) { return column >= a.colStart && column <= a.colEnd; });
    if (owner == asmFileInfoList.end()) {
      ++unassigned;
      continue;
    }
    byUc[owner->ucNumber].push_back(write);
  }

  if (unassigned > 0)
    xrt_core::message::send(severity_level::debug, "XRT",
        "AIE dtrace: " + std::to_string(unassigned)
        + " begin-block register writes are outside every control program's columns and were dropped.");

  return byUc;
}

uint64_t AieDtraceCTWriter::calculateCounterAddress(uint8_t column, uint8_t row,
                                                      uint8_t counterNumber,
                                                      const std::string& module)
{
  // Use the partition-relative column directly so that CT addresses remain
  // relative to the partition's start column.
  uint64_t tileAddress = (static_cast<uint64_t>(column) << columnShift) |
                         (static_cast<uint64_t>(row) << rowShift);

  // Get base offset for module type
  uint64_t baseOffset = getModuleBaseOffset(module);

  // Counter offset (each counter is 4 bytes apart)
  uint64_t counterOffset = counterNumber * 4;

  return tileAddress + baseOffset + counterOffset;
}

uint64_t AieDtraceCTWriter::getModuleBaseOffset(const std::string& module)
{
  if (module == "aie")
    return CORE_MODULE_BASE_OFFSET;
  else if (module == "aie_memory")
    return MEMORY_MODULE_BASE_OFFSET;
  else if (module == "memory_tile")
    return MEM_TILE_BASE_OFFSET;
  else if (module == "interface_tile")
    return SHIM_TILE_BASE_OFFSET;
  else
    return CORE_MODULE_BASE_OFFSET;  // Default to core module
}

std::string AieDtraceCTWriter::formatAddress(uint64_t address)
{
  std::stringstream ss;
  ss << "0x" << std::hex << std::setfill('0') << std::setw(10) << address;
  return ss.str();
}

bool AieDtraceCTWriter::isThroughputMetric(const std::string& metricSet)
{
  return (metricSet.find("throughput") != std::string::npos) ||
         (metricSet.find("bandwidth") != std::string::npos);
}

std::string AieDtraceCTWriter::getPortDirection(const std::string& metricSet, uint64_t payload)
{
  // Direction is from AIE/application perspective:
  // - "input" = data read FROM DDR into AIE = MM2S channels (Memory-Mapped to Stream)
  // - "output" = data written TO DDR from AIE = S2MM channels (Stream to Memory-Mapped)
  //
  // Stream switch port types:
  // - S2MM channels use master ports (isMaster=true) = output (AIE writing to DDR)
  // - MM2S channels use slave ports (isMaster=false) = input (AIE reading from DDR)
  
  // For interface tile ddr_bandwidth, read_bandwidth, write_bandwidth - use payload
  // These metrics can have mixed input/output ports per tile
  if (metricSet == "ddr_bandwidth" || 
      metricSet == "read_bandwidth" || 
      metricSet == "write_bandwidth") {
    constexpr uint8_t PAYLOAD_IS_MASTER_SHIFT = 8;
    bool isMaster = (payload >> PAYLOAD_IS_MASTER_SHIFT) & 0x1;
    return isMaster ? "output" : "input";
  }
  
  // peak_read_bandwidth: MM2S channels (read from DDR = input to AIE)
  if (metricSet == "peak_read_bandwidth") {
    return "input";
  }
  
  // peak_write_bandwidth: S2MM channels (write to DDR = output from AIE)
  if (metricSet == "peak_write_bandwidth") {
    return "output";
  }
  
  // For input/mm2s metrics - always input direction (data into AIE)
  if (metricSet.find("input") != std::string::npos || 
      metricSet.find("mm2s") != std::string::npos) {
    return "input";
  }
  
  // For output/s2mm metrics - always output direction (data from AIE)
  if (metricSet.find("output") != std::string::npos || 
      metricSet.find("s2mm") != std::string::npos) {
    return "output";
  }
  
  return "";  // Not a throughput metric with port direction
}

bool AieDtraceCTWriter::writeCTFile(const std::vector<ASMFileInfo>& asmFileInfoList,
                                      const std::vector<CTCounterInfo>& allCounters,
                                      const std::string& outputPath)
{
  std::ofstream ctFile(outputPath);

  if (!ctFile.is_open()) {
    std::stringstream msg;
    msg << "Unable to create CT file: " << outputPath;
    xrt_core::message::send(severity_level::warning, "XRT", msg.str());
    return false;
  }

  // Write header comment
  ctFile << "# Auto-generated CT file for AIE Dtrace counters\n";
  ctFile << "# Generated by XRT AIE Dtrace Plugin\n";
  ctFile << "# Counter metadata is embedded in the begin block (# COUNTER_METADATA_BEGIN/END)\n\n";

  // Write begin block with embedded counter metadata
  ctFile << "begin\n";
  ctFile << "{\n";
  ctFile << "    ts_start = timestamp32()\n";
  ctFile << "@blockopen\n";
  ctFile << "# COUNTER_METADATA_BEGIN\n";
  ctFile << "# {\n";

  // Device-wide counter list (same fields as AieProfileCTWriter::writeCTFile begin block)
  ctFile << "#   \"counter_metadata\": [\n";
  for (size_t i = 0; i < allCounters.size(); i++) {
    const auto& counter = allCounters[i];
    ctFile << "#     {\"column\": " << static_cast<int>(counter.column)
           << ", \"row\": " << static_cast<int>(counter.row)
           << ", \"counter\": " << static_cast<int>(counter.counterNumber)
           << ", \"module\": \"" << counter.module
           << "\", \"address\": \"" << formatAddress(counter.address) << "\"";
    if (!counter.metricSet.empty()) {
      ctFile << ", \"metric_set\": \"" << counter.metricSet << "\"";
    }
    if (!counter.portDirection.empty()) {
      ctFile << ", \"port_direction\": \"" << counter.portDirection << "\"";
    }
    ctFile << "}";
    if (i < allCounters.size() - 1)
      ctFile << ",";
    ctFile << "\n";
  }
  ctFile << "#   ],\n";

  // Collect ASM groups that have counters
  std::vector<const ASMFileInfo*> metaGroups;
  for (const auto& asmFileInfo : asmFileInfoList) {
    if (!asmFileInfo.counters.empty())
      metaGroups.push_back(&asmFileInfo);
  }

  for (size_t g = 0; g < metaGroups.size(); g++) {
    const auto& asmFileInfo = *metaGroups[g];
    ctFile << "#   \"" << asmFileInfo.asmId << "\": [\n";

    for (size_t c = 0; c < asmFileInfo.counters.size(); c++) {
      const auto& ctr = asmFileInfo.counters[c];
      ctFile << "#     {\"col\": " << static_cast<int>(ctr.column)
             << ", \"row\": " << static_cast<int>(ctr.row)
             << ", \"ctr\": " << static_cast<int>(ctr.counterNumber)
             << ", \"module\": \"" << ctr.module << "\""
             << ", \"dir\": ";

      if (ctr.portDirection == "input")
        ctFile << "\"i\"";
      else if (ctr.portDirection == "output")
        ctFile << "\"o\"";
      else
        ctFile << "null";

      ctFile << "}";
      if (c < asmFileInfo.counters.size() - 1)
        ctFile << ",";
      ctFile << "\n";
    }

    ctFile << "#   ]";
    if (g < metaGroups.size() - 1)
      ctFile << ",";
    ctFile << "\n";
  }

  ctFile << "# }\n";
  ctFile << "# COUNTER_METADATA_END\n";
  ctFile << "@blockclose\n";
  ctFile << "}\n\n";

  // Write jprobe blocks for each ASM file
  for (const auto& asmFileInfo : asmFileInfoList) {
    if (asmFileInfo.timestamps.empty() || asmFileInfo.counters.empty())
      continue;

    std::string basename = fs::path(asmFileInfo.filename).filename().string();

    // Write comment
    ctFile << "# Probes for " << basename 
           << " (columns " << asmFileInfo.colStart << "-" << asmFileInfo.colEnd << ")\n";

    // Build line number list for jprobe
    std::stringstream lineList;
    lineList << "line";
    for (size_t i = 0; i < asmFileInfo.timestamps.size(); i++) {
      if (i > 0)
        lineList << ",";
      lineList << asmFileInfo.timestamps[i].lineNumber;
    }

    // Write jprobe declaration
    ctFile << "jprobe:" << basename 
           << ":uc" << asmFileInfo.ucNumber 
           << ":" << lineList.str() << "\n";
    ctFile << "{\n";
    ctFile << "    ts_" << asmFileInfo.asmId << " = timestamp32()\n";

    // Write counter reads. Each counter is assigned a sequential result
    // variable (_0, _1, _2, ...) so the dtrace JSON dump emits one key per
    // counter ("_0", "_1", ...) in probe order; counter semantics are provided
    // by the COUNTER_METADATA block above.
    for (size_t i = 0; i < asmFileInfo.counters.size(); i++) {
      ctFile << "    _" << i << " = read_reg("
             << formatAddress(asmFileInfo.counters[i].address) << ")\n";
    }

    ctFile << "}\n\n";
  }

  // Write end block
  ctFile << "end\n";
  ctFile << "{\n";
  ctFile << "    ts_end = timestamp32()\n";
  ctFile << "}\n";

  ctFile.close();

  std::stringstream msg;
  msg << "Generated CT file with embedded counter metadata: " << outputPath;
  xrt_core::message::send(severity_level::info, "XRT", msg.str());

  return true;
}

std::vector<uint8_t> AieDtraceCTWriter::getShimTileColumns(void* hwctx)
{
  std::vector<uint8_t> columns;
  
  if (!hwctx) {
    xrt_core::message::send(severity_level::debug, "XRT",
        "AIE dtrace: No hwctx provided for shim column discovery");
    return columns;
  }

  try {
    const auto partition = aie::dtrace::getPartitionGeometry(hwctx);
    if (!partition.valid) {
      xrt_core::message::send(severity_level::debug, "XRT",
          "AIE dtrace: No partition info available");
      return columns;
    }

    const uint8_t numCols = static_cast<uint8_t>(partition.numCols);

    // Relative columns from the design's first column to the end of the partition
    for (uint8_t i = designStartCol; i < numCols; ++i) {
      columns.push_back(i);
    }

    std::stringstream msg;
    msg << "AIE dtrace: Found " << columns.size() << " shim columns (relative: "
        << static_cast<int>(designStartCol) << "-" << static_cast<int>(numCols - 1) << ")";
    xrt_core::message::send(severity_level::debug, "XRT", msg.str());
  }
  catch (const std::exception& e) {
    std::stringstream msg;
    msg << "AIE dtrace: Error getting shim columns: " << e.what();
    xrt_core::message::send(severity_level::warning, "XRT", msg.str());
  }

  return columns;
}

std::vector<BandwidthCounterConfig> AieDtraceCTWriter::getBandwidthCounterConfigs(
    const std::string& metricSet, uint8_t channel)
{
  // detailed_ddr_read_bandwidth / detailed_ddr_write_bandwidth: 4 counters all on
  // the same DMA channel, each measuring a different aspect via direct NoC0 DMA
  // events. dmaPortIndex is unused (no stream-switch port monitoring).
  if (isDetailedBandwidth(metricSet)) {
    bool isWrite     = (metricSet == "detailed_ddr_write_bandwidth");
    bool isMaster    = isWrite;                       // S2MM=master/output, MM2S=slave/input
    std::string dir  = isWrite ? "output" : "input";
    uint8_t ch       = (channel <= 1) ? channel : 0;
    // Counter 0 monitors PORT_RUNNING on the stream-switch port that connects to
    // the selected DMA channel (same VE2 port mapping as ddr_bandwidth):
    //   S2MM ch0 master South1 => 3, S2MM ch1 master South3 => 5
    //   MM2S ch0 slave  South3 => 5, MM2S ch1 slave  South7 => 9
    uint8_t runPortIndex = isWrite ? ((ch == 0) ? 3 : 5)
                                   : ((ch == 0) ? 5 : 9);
    // Starvation/backpressure are memory- vs stream-side depending on direction:
    //   MM2S (read):  memory_starvation, stream_backpressure
    //   S2MM (write): stream_starvation, memory_backpressure
    std::string starvationType   = isWrite ? "stream_starvation"   : "memory_starvation";
    std::string backpressureType = isWrite ? "memory_backpressure" : "stream_backpressure";
    return {
      {0, ch, runPortIndex, isMaster, dir, "running"},      // Counter 0: PORT_RUNNING (stream-switch port)
      {1, ch, 0, isMaster, dir, "lock"},                    // Counter 1: stalled_lock
      {2, ch, 0, isMaster, dir, starvationType},            // Counter 2: starvation (memory/stream)
      {3, ch, 0, isMaster, dir, backpressureType}           // Counter 3: backpressure (memory/stream)
    };
  }

  // VE2 shim tile DMA port indices for stream switch event monitoring
  // These port indices are architecture-specific and map to the physical
  // stream switch ports that connect to the DMA channels.
  //
  // Direction is from AIE/application perspective:
  // - "input" = data read FROM DDR into AIE = MM2S channels (Memory-Mapped to Stream)
  // - "output" = data written TO DDR from AIE = S2MM channels (Stream to Memory-Mapped)
  //
  // For VE2 shim tiles:
  // - S2MM (master) ports: Stream switch master port feeds data to DMA S2MM = output
  // - MM2S (slave) ports: Stream switch slave port receives data from DMA MM2S = input
  //
  // Port encoding in Stream_Switch_Event_Port_Selection register:
  // - Bits [4:0]: Port index
  // - Bit [5]: 0 = slave, 1 = master
  //
  // VE2 shim tile port mapping:
  // - S2MM ch0: master South1 => port index 3 (output)
  // - S2MM ch1: master South3 => port index 5 (output)
  // - MM2S ch0: slave South3  => port index 5 (input)
  // - MM2S ch1: slave South7  => port index 9 (input)
  //
  // For peak_read_bandwidth: 2 MM2S channels with RUNNING + STALL events (read from DDR = input)
  // For peak_write_bandwidth: 2 S2MM channels with RUNNING + STALL events (write to DDR = output)
  // For ddr_bandwidth/read_bandwidth/write_bandwidth: 4 ports with RUNNING events only
  //
  // counterNumber, channel, dmaPortIndex, isMaster, direction, eventType
  if (metricSet == "peak_read_bandwidth") {
    // MM2S ch0/ch1 with RUNNING + STALL events for peak read bandwidth (read from DDR = input)
    return {
      {0, 0, 5, false, "input", "running"},   // Counter 0: MM2S Ch0 RUNNING
      {1, 0, 5, false, "input", "stalled"},   // Counter 1: MM2S Ch0 STALL
      {2, 1, 9, false, "input", "running"},   // Counter 2: MM2S Ch1 RUNNING
      {3, 1, 9, false, "input", "stalled"}    // Counter 3: MM2S Ch1 STALL
    };
  }
  else if (metricSet == "peak_write_bandwidth") {
    // S2MM ch0/ch1 with RUNNING + STALL events for peak write bandwidth (write to DDR = output)
    return {
      {0, 0, 3, true, "output", "running"},   // Counter 0: S2MM Ch0 RUNNING
      {1, 0, 3, true, "output", "stalled"},   // Counter 1: S2MM Ch0 STALL
      {2, 1, 5, true, "output", "running"},   // Counter 2: S2MM Ch1 RUNNING
      {3, 1, 5, true, "output", "stalled"}    // Counter 3: S2MM Ch1 STALL
    };
  }
  // Default: ddr_bandwidth, read_bandwidth, write_bandwidth
  return {
    {0, 0, 5, false, "input",  "running"},  // Counter 0: MM2S Ch0 (slave South3) - input from DDR
    {1, 1, 9, false, "input",  "running"},  // Counter 1: MM2S Ch1 (slave South7) - input from DDR
    {2, 0, 3, true,  "output", "running"},  // Counter 2: S2MM Ch0 (master South1) - output to DDR
    {3, 1, 5, true,  "output", "running"}   // Counter 3: S2MM Ch1 (master South3) - output to DDR
  };
}

std::vector<CTRegisterWrite> AieDtraceCTWriter::generateStreamSwitchPortConfig(
    uint8_t column, const std::string& metricSet, uint8_t channel)
{
  std::vector<CTRegisterWrite> writes;

  uint64_t tileAddress = (static_cast<uint64_t>(column) << columnShift) |
                         (static_cast<uint64_t>(SHIM_ROW) << rowShift);
  uint64_t regAddr = tileAddress + STREAM_SWITCH_EVENT_PORT_SEL_OFFSET;

  auto configs = getBandwidthCounterConfigs(metricSet, channel);

  // Build the per-counter list into the SS event-port slots that the perf
  // counter events actually reference. Each Port_Running_N / Port_Stalled_N
  // event reads logical SS port N (encoded in the event ID), so the SS port
  // packing depends on the event-to-counter mapping in generatePerfCounterConfig.
  //
  // ddr_bandwidth / read_bandwidth / write_bandwidth: Counters 0..3 use events
  //   Port_Running_0..3, so each counter monitors a unique logical SS port and
  //   configs[i] maps directly onto logical SS slot i.
  //
  // peak_read_bandwidth / peak_write_bandwidth: Counters 0,1 share logical SS
  //   port 0 (Port_Running_0 + Port_Stalled_0 for channel 0) and Counters 2,3
  //   share logical SS port 1 (Port_Running_1 + Port_Stalled_1 for channel 1).
  //   So the channel-0 config goes into slot 0 and the channel-1 config (which
  //   sits at configs[2] in the per-counter list) goes into slot 1; slots 2
  //   and 3 are not consumed by any event and are left zero.
  std::vector<BandwidthCounterConfig> slotConfigs;
  if (isDetailedBandwidth(metricSet)) {
    // Only counter 0 (PORT_RUNNING_0) reads a stream-switch port; counters 1-3
    // use direct DMA events. Route logical SS port 0 to the channel's DMA port.
    if (!configs.empty())
      slotConfigs.push_back(configs[0]);
  } else if (metricSet == "peak_read_bandwidth" || metricSet == "peak_write_bandwidth") {
    if (configs.size() >= 3) {
      slotConfigs.push_back(configs[0]);
      slotConfigs.push_back(configs[2]);
    } else {
      slotConfigs = configs;
    }
  } else {
    slotConfigs = configs;
  }

  // Build the register value: up to 4 ports packed into 32 bits, 8 bits per port
  // Each port: bits [4:0] = DMA port index, bit [5] = slave(0)/master(1)
  uint32_t regValue = 0;
  for (size_t i = 0; i < slotConfigs.size() && i < PORTS_PER_REGISTER; ++i) {
    const auto& cfg = slotConfigs[i];
    uint8_t slaveOrMaster = cfg.isMaster ? 1 : 0;
    uint8_t bitOffset = static_cast<uint8_t>(i) * 8;
    regValue |= (static_cast<uint32_t>(cfg.dmaPortIndex) << bitOffset)
              | (static_cast<uint32_t>(slaveOrMaster) << (bitOffset + 5));
  }

  std::stringstream comment;
  comment << "SS port sel @ col " << static_cast<int>(column);
  if (metricSet == "peak_read_bandwidth")
    comment << " (MM2S ch0,ch1 x2 for running+stall)";
  else if (metricSet == "peak_write_bandwidth")
    comment << " (S2MM ch0,ch1 x2 for running+stall)";
  else if (isDetailedBandwidth(metricSet))
    comment << " (" << ((metricSet == "detailed_ddr_read_bandwidth") ? "mm2s" : "s2mm")
            << " ch" << static_cast<int>((channel <= 1) ? channel : 0) << " port_running)";
  else
    comment << " (MM2S ch0,ch1; S2MM ch0,ch1)";

  CTRegisterWrite write;
  write.address = regAddr;
  write.value = regValue;
  write.comment = comment.str();
  writes.push_back(write);

  return writes;
}

std::vector<CTRegisterWrite> AieDtraceCTWriter::generatePerfCounterConfig(
    uint8_t column, const std::string& metricSet, uint8_t channel)
{
  std::vector<CTRegisterWrite> writes;

  uint64_t tileAddress = (static_cast<uint64_t>(column) << columnShift) |
                         (static_cast<uint64_t>(SHIM_ROW) << rowShift);

  // Performance counter register addresses (aie2ps_pl_module):
  // Performance_Counter0-3: 0x00031020, 0x00031024, 0x00031028, 0x0003102C
  constexpr uint64_t PERF_COUNTER0_OFFSET = 0x00031020;

  // Reset performance counters 0-3 to zero
  for (uint8_t i = 0; i < 4; ++i) {
    CTRegisterWrite write;
    write.address = tileAddress + PERF_COUNTER0_OFFSET + (i * 4);
    write.value = 0;
    write.comment = "Reset PerfCounter" + std::to_string(i) + " @ col " + std::to_string(column);
    writes.push_back(write);
  }

  // Performance control register addresses (aie2ps_pl_module):
  // Performance_Ctrl0: 0x00031000 - Counters 0,1 start/stop events
  // Performance_Ctrl2: 0x0003100C - Counters 2,3 start/stop events
  constexpr uint64_t PERF_CTRL0_OFFSET = 0x00031000;
  constexpr uint64_t PERF_CTRL2_OFFSET = 0x0003100C;

  // detailed_ddr_read_bandwidth (MM2S) / detailed_ddr_write_bandwidth (S2MM):
  // 4 counters on a single DMA channel. Counter 0 measures PORT_RUNNING on the
  // channel's stream-switch port (routed via generateStreamSwitchPortConfig);
  // the rest use direct NoC0 PL-tile DMA events (XAIE2PS_EVENTS_PL_NOC0_DMA_*).
  // Channel selects ch0/ch1 of MM2S or S2MM.
  //   PC0: start = stop = PORT_RUNNING_0
  //   PC1: start = stop = STALLED_LOCK
  //   PC2: start = stop = STARVATION  (MM2S: memory, S2MM: stream)
  //   PC3: start = stop = BACKPRESSURE (MM2S: stream, S2MM: memory)
  if (isDetailedBandwidth(metricSet)) {
    // Counter 0 reads stream-switch logical port 0 (PORT_RUNNING_0_PL).
    constexpr uint8_t PORT_RUNNING_0_PL_EVENT = 0x86;  // 134

    uint8_t ch = (channel <= 1) ? channel : 0;
    uint8_t stalledLock, starvation, backpressure;

    if (metricSet == "detailed_ddr_read_bandwidth") {
      // MM2S channel ch
      stalledLock  = (ch == 0) ? 28 : 29;  // PL_NOC0_DMA_MM2S_{0,1}_STALLED_LOCK
      starvation   = (ch == 0) ? 36 : 37;  // PL_NOC0_DMA_MM2S_{0,1}_MEMORY_STARVATION
      backpressure = (ch == 0) ? 32 : 33;  // PL_NOC0_DMA_MM2S_{0,1}_STREAM_BACKPRESSURE
    }
    else {
      // detailed_ddr_write_bandwidth: S2MM channel ch
      stalledLock  = (ch == 0) ? 26 : 27;  // PL_NOC0_DMA_S2MM_{0,1}_STALLED_LOCK
      starvation   = (ch == 0) ? 30 : 31;  // PL_NOC0_DMA_S2MM_{0,1}_STREAM_STARVATION
      backpressure = (ch == 0) ? 34 : 35;  // PL_NOC0_DMA_S2MM_{0,1}_MEMORY_BACKPRESSURE
    }

    std::string dir = (metricSet == "detailed_ddr_read_bandwidth") ? "mm2s" : "s2mm";

    // PerfCtrl0: [7:0]=Cnt0_Start, [15:8]=Cnt0_Stop, [23:16]=Cnt1_Start, [31:24]=Cnt1_Stop
    {
      uint32_t regValue = 0;
      regValue |= (static_cast<uint32_t>(PORT_RUNNING_0_PL_EVENT) & 0xFF) << 0;   // Cnt0 start = port_running_0
      regValue |= (static_cast<uint32_t>(PORT_RUNNING_0_PL_EVENT) & 0xFF) << 8;   // Cnt0 stop  = port_running_0
      regValue |= (static_cast<uint32_t>(stalledLock)  & 0xFF) << 16;  // Cnt1 start = stalled_lock
      regValue |= (static_cast<uint32_t>(stalledLock)  & 0xFF) << 24;  // Cnt1 stop  = stalled_lock

      CTRegisterWrite write;
      write.address = tileAddress + PERF_CTRL0_OFFSET;
      write.value = regValue;
      write.comment = "PerfCtrl0 @ col " + std::to_string(column) + " (" + dir + " ch"
                    + std::to_string(ch) + ": port_running,lock)";
      writes.push_back(write);
    }

    // PerfCtrl2: [7:0]=Cnt2_Start, [15:8]=Cnt2_Stop, [23:16]=Cnt3_Start, [31:24]=Cnt3_Stop
    {
      uint32_t regValue = 0;
      regValue |= (static_cast<uint32_t>(starvation)   & 0xFF) << 0;   // Cnt2 start = starvation
      regValue |= (static_cast<uint32_t>(starvation)   & 0xFF) << 8;   // Cnt2 stop  = starvation
      regValue |= (static_cast<uint32_t>(backpressure) & 0xFF) << 16;  // Cnt3 start = backpressure
      regValue |= (static_cast<uint32_t>(backpressure) & 0xFF) << 24;  // Cnt3 stop  = backpressure

      CTRegisterWrite write;
      write.address = tileAddress + PERF_CTRL2_OFFSET;
      write.value = regValue;
      write.comment = "PerfCtrl2 @ col " + std::to_string(column) + " (" + dir + " ch"
                    + std::to_string(ch) + ": starvation,backpressure)";
      writes.push_back(write);
    }

    return writes;
  }

  // PORT_RUNNING and PORT_STALLED events for aie2ps shim tile
  // Port_Running_N events: 134, 138, 142, 146 (decimal)
  // Port_Stalled_N events: 135, 139, 143, 147 (decimal)
  constexpr uint8_t PORT_RUNNING_0_PL_EVENT = 0x86;  // 134
  constexpr uint8_t PORT_STALLED_0_PL_EVENT = 0x87;  // 135
  constexpr uint8_t PORT_RUNNING_1_PL_EVENT = 0x8A;  // 138
  constexpr uint8_t PORT_STALLED_1_PL_EVENT = 0x8B;  // 139
  constexpr uint8_t PORT_RUNNING_2_PL_EVENT = 0x8E;  // 142
  constexpr uint8_t PORT_RUNNING_3_PL_EVENT = 0x92;  // 146

  uint8_t startEvents[4];

  if (metricSet == "peak_read_bandwidth" || metricSet == "peak_write_bandwidth") {
    // For peak bandwidth: Counter 0,2 = RUNNING, Counter 1,3 = STALLED
    // This allows calculating peak BW = bytes / running_cycles (excluding stalls)
    startEvents[0] = PORT_RUNNING_0_PL_EVENT;  // Ch0 running
    startEvents[1] = PORT_STALLED_0_PL_EVENT;  // Ch0 stalled
    startEvents[2] = PORT_RUNNING_1_PL_EVENT;  // Ch1 running
    startEvents[3] = PORT_STALLED_1_PL_EVENT;  // Ch1 stalled
  } else {
    // Default: ddr_bandwidth, read_bandwidth, write_bandwidth
    // All 4 counters use PORT_RUNNING events for total throughput
    startEvents[0] = PORT_RUNNING_0_PL_EVENT;
    startEvents[1] = PORT_RUNNING_1_PL_EVENT;
    startEvents[2] = PORT_RUNNING_2_PL_EVENT;
    startEvents[3] = PORT_RUNNING_3_PL_EVENT;
  }

  // Performance_Ctrl0: counters 0 and 1
  // Bit layout: [31:24]=Cnt1_Stop, [23:16]=Cnt1_Start, [15:8]=Cnt0_Stop, [7:0]=Cnt0_Start
  {
    uint32_t regValue = 0;
    regValue |= (static_cast<uint32_t>(startEvents[0]) & 0xFF) << 0;   // Cnt0_Start_Event
    regValue |= (static_cast<uint32_t>(startEvents[0]) & 0xFF) << 8;   // Cnt0_Stop_Event
    regValue |= (static_cast<uint32_t>(startEvents[1]) & 0xFF) << 16;  // Cnt1_Start_Event
    regValue |= (static_cast<uint32_t>(startEvents[1]) & 0xFF) << 24;  // Cnt1_Stop_Event

    CTRegisterWrite write;
    write.address = tileAddress + PERF_CTRL0_OFFSET;
    write.value = regValue;
    write.comment = "PerfCtrl0 @ col " + std::to_string(column) + " (ctr0,ctr1)";
    writes.push_back(write);
  }

  // Performance_Ctrl2: counters 2 and 3
  // Bit layout: [31:24]=Cnt3_Stop, [23:16]=Cnt3_Start, [15:8]=Cnt2_Stop, [7:0]=Cnt2_Start
  {
    uint32_t regValue = 0;
    regValue |= (static_cast<uint32_t>(startEvents[2]) & 0xFF) << 0;   // Cnt2_Start_Event
    regValue |= (static_cast<uint32_t>(startEvents[2]) & 0xFF) << 8;   // Cnt2_Stop_Event
    regValue |= (static_cast<uint32_t>(startEvents[3]) & 0xFF) << 16;  // Cnt3_Start_Event
    regValue |= (static_cast<uint32_t>(startEvents[3]) & 0xFF) << 24;  // Cnt3_Stop_Event

    CTRegisterWrite write;
    write.address = tileAddress + PERF_CTRL2_OFFSET;
    write.value = regValue;
    write.comment = "PerfCtrl2 @ col " + std::to_string(column) + " (ctr2,ctr3)";
    writes.push_back(write);
  }

  return writes;
}

std::vector<CTCounterInfo> AieDtraceCTWriter::generateBandwidthCounters(
    const std::vector<uint8_t>& shimColumns, const std::string& metricSet, uint8_t channel)
{
  std::vector<CTCounterInfo> counters;
  auto configs = getBandwidthCounterConfigs(metricSet, channel);

  for (uint8_t column : shimColumns) {
    for (const auto& cfg : configs) {
      CTCounterInfo info;
      info.column = column;
      info.row = SHIM_ROW;
      info.counterNumber = cfg.counterNumber;
      info.channel = cfg.channel;
      info.module = "interface_tile";
      info.address = calculateCounterAddress(column, SHIM_ROW, cfg.counterNumber, "interface_tile");
      info.metricSet = metricSet;
      info.portDirection = cfg.direction;
      info.eventType = cfg.eventType;
      counters.push_back(info);
    }
  }

  return counters;
}

void AieDtraceCTWriter::writeRegisterWrites(
    std::ofstream& ctFile, const std::vector<CTRegisterWrite>& writes)
{
  if (writes.empty())
    return;

  ctFile << "\n    # Hardware configuration for the performance counters\n";
  for (const auto& write : writes) {
    if (!write.comment.empty())
      ctFile << "    # " << write.comment << "\n";

    auto hex32 = [&ctFile](uint32_t value) -> std::ostream& {
      return ctFile << "0x" << std::hex << std::setfill('0') << std::setw(8)
                    << value << std::dec;
    };

    if (write.mask != 0xFFFFFFFF) {
      ctFile << "    mask_write_reg(" << formatAddress(write.address) << ", ";
      hex32(write.mask) << ", ";
      hex32(write.value) << ")\n";
    }
    else {
      ctFile << "    write_reg(" << formatAddress(write.address) << ", ";
      hex32(write.value) << ")\n";
    }
  }
  ctFile << "\n";
}

void AieDtraceCTWriter::writeCounterMetadata(
    std::ofstream& ctFile, const std::vector<ASMFileInfo>& asmFileInfoList)
{
  ctFile << "# COUNTER_METADATA_BEGIN\n";
  ctFile << "# {\n";

  // Per-UC counter metadata groupings only
  std::vector<const ASMFileInfo*> metaGroups;
  for (const auto& asmFileInfo : asmFileInfoList) {
    if (!asmFileInfo.counters.empty())
      metaGroups.push_back(&asmFileInfo);
  }

  for (size_t g = 0; g < metaGroups.size(); g++) {
    const auto& asmFileInfo = *metaGroups[g];
    ctFile << "#   \"" << asmFileInfo.asmId << "\": [\n";

    for (size_t c = 0; c < asmFileInfo.counters.size(); c++) {
      const auto& ctr = asmFileInfo.counters[c];
      // The module disambiguates counters that share a tile and counter number, as the
      // core and memory module counters of the compute_io_bound tile do.
      std::string modTag = "core";
      if (ctr.module == "aie_memory")
        modTag = "mem";
      else if (ctr.module == "interface_tile")
        modTag = "shim";
      else if (ctr.module == "memory_tile")
        modTag = "memtile";

      ctFile << "#     {\"col\": " << static_cast<int>(ctr.column)
             << ", \"row\": " << static_cast<int>(ctr.row)
             << ", \"ctr\": " << static_cast<int>(ctr.counterNumber)
             << ", \"ch\": " << static_cast<int>(ctr.channel)
             << ", \"mod\": \"" << modTag << "\""
             << ", \"dir\": ";

      if (ctr.portDirection == "input")
        ctFile << "\"i\"";
      else if (ctr.portDirection == "output")
        ctFile << "\"o\"";
      else
        ctFile << "null";

      if (!ctr.eventType.empty()) {
        ctFile << ", \"event\": ";
        if (ctr.eventType == "running")
          ctFile << "\"r\"";
        else if (ctr.eventType == "stalled")
          ctFile << "\"s\"";
        else if (ctr.eventType == "clock")
          ctFile << "\"c\"";
        else if (ctr.eventType == "running_tlast")
          ctFile << "\"t\"";
        else
          ctFile << "\"" << ctr.eventType << "\"";
      }

      ctFile << "}";
      if (c < asmFileInfo.counters.size() - 1)
        ctFile << ",";
      ctFile << "\n";
    }

    ctFile << "#   ]";
    if (g < metaGroups.size() - 1)
      ctFile << ",";
    ctFile << "\n";
  }

  ctFile << "# }\n";
  ctFile << "# COUNTER_METADATA_END\n";
}

bool AieDtraceCTWriter::updateRunMetadata(const std::string& outputPath, const CTRunMetadata& runs)
{
  // Never modify a CT in place: another run may be opening it for programming.
  std::ifstream input(outputPath, std::ios::binary | std::ios::ate);
  const std::streamoff size = input.tellg();
  if (size <= 0)
    return false;
  std::string contents(static_cast<size_t>(size), '\0');
  if (!input.seekg(0).read(contents.data(), size))
    return false;

  const auto begin = contents.find(runMetadataBegin);
  const auto end = contents.find(runMetadataEnd);
  if (begin == std::string::npos || end == std::string::npos || end <= begin)
    return false;
  contents.replace(begin, end + runMetadataEnd.size() - begin, formatRunMetadata(runs));

  const auto tempPath = outputPath + ".tmp.runs." + std::to_string(runs.runIds.size());
  auto* output = std::fopen(tempPath.c_str(), "wbx");
  if (!output)
    return false;
  const auto written = std::fwrite(contents.data(), 1, contents.size(), output);
  if (std::fclose(output) == 0 && written == contents.size()
      && std::rename(tempPath.c_str(), outputPath.c_str()) == 0)
    return true;

  std::remove(tempPath.c_str());
  return false;
}

bool AieDtraceCTWriter::writeCounterCTFile(
    const std::vector<ASMFileInfo>& asmFileInfoList,
    const std::vector<CTCounterInfo>& allCounters,
    const std::map<int, std::vector<CTRegisterWrite>>& beginWritesByUc,
    const std::string& outputPath,
    const CTRunMetadata& runs)
{
  std::ofstream ctFile(outputPath);

  if (!ctFile.is_open()) {
    std::stringstream msg;
    msg << "Unable to create CT file: " << outputPath;
    xrt_core::message::send(severity_level::warning, "XRT", msg.str());
    return false;
  }

  const bool hasL2L2Counters = std::any_of(allCounters.begin(), allCounters.end(),
      [](const CTCounterInfo& ctr) { return ctr.metricSet == "input_ports"; });

  ctFile << "# Auto-generated CT file for AIE counter monitoring\n";
  ctFile << "# Generated by XRT AIE Dtrace Plugin\n";
  ctFile << "# Hardware configuration is embedded in the per-UC begin blocks (write_reg)\n";
  if (hasL2L2Counters)
    ctFile << "# Memtile L2-L2 inter-stamp halo counters when tile_based_memory_tile_metrics includes input_ports\n";
  ctFile << "\n";

  // aiebu allows one begin block per UC. Readers of the CT file expect a single
  // COUNTER_METADATA block, so only the lowest UC's begin block carries it.
  bool metadataWritten = false;
  for (const auto& [uc, writes] : beginWritesByUc) {
    ctFile << "begin:uc" << uc << "\n";
    ctFile << "{\n";
    ctFile << "    ts_start = timestamp32()\n";
    writeRegisterWrites(ctFile, writes);
    if (!metadataWritten) {
      ctFile << "@blockopen\n";
      if (!runs.runIds.empty())
        ctFile << formatRunMetadata(runs);
      writeCounterMetadata(ctFile, asmFileInfoList);
      ctFile << "@blockclose\n";
      metadataWritten = true;
    }
    ctFile << "}\n\n";
  }

  // Timestamp reads and clock-stop writes share one ascending line list.
  // Emitting either group as its own block leaves the later group unreachable.
  writePlioReadWindowProbes(ctFile, asmFileInfoList);

  ctFile << "end\n";
  ctFile << "{\n";
  ctFile << "    ts_end = timestamp32()\n";
  ctFile << "}\n";

  ctFile.close();
  if (!ctFile) {
    xrt_core::message::send(severity_level::warning, "XRT",
        "AIE dtrace: Failed to write CT file: " + outputPath);
    return false;
  }

  std::stringstream msg;
  msg << "Generated CT file: " << outputPath
      << " (" << allCounters.size() << " counters, "
      << beginWritesByUc.size() << " begin blocks)";
  xrt_core::message::send(severity_level::info, "XRT", msg.str());

  return true;
}

void AieDtraceCTWriter::writePlioReadWindowProbes(
    std::ofstream& ctFile, const std::vector<ASMFileInfo>& asmFileInfoList)
{
  bool anyClock = false;
  for (const auto& asmFileInfo : asmFileInfoList) {
    for (const auto& ctr : asmFileInfo.counters) {
      if (ctr.metricSet == "plio_read_bandwidth" && ctr.eventType == "clock")
        anyClock = true;
    }
  }

  const auto tasksByUc = anyClock
      ? xdp::aie::dtrace::parsePlWtsJson()
      : std::map<int, std::vector<xdp::aie::dtrace::PlWtsProbe>>{};
  std::map<int, bool> usedUc;

  // The control program that reads a gate's counter 2 also carries its writes.
  auto gatesFor = [&](const ASMFileInfo& asmFileInfo) {
    std::vector<const LockStallGate*> gates;
    for (const auto& gate : lockStallGates) {
      const uint64_t counter2Address = gate.tileAddress + CM_PERF_COUNTER0 + 8;
      if (std::any_of(asmFileInfo.counters.begin(), asmFileInfo.counters.end(),
                      [&](const CTCounterInfo& ctr) { return ctr.address == counter2Address; }))
        gates.push_back(&gate);
    }
    return gates;
  };

  // One timestamp jprobe for a contiguous run of SAVE_TIMESTAMPS lines. A gate loads a
  // different threshold at every line, so there each line is its own jprobe, and every
  // counter is read before any gate resets its counter 2.
  auto writeTimestampProbe = [&](const ASMFileInfo& asmFileInfo,
                                 const std::vector<uint32_t>& lines) {
    // A timestamps-only CT (no counters) still emits a ts_ read per line; the
    // per-counter read_reg loop below simply produces nothing.
    if (lines.empty())
      return;

    const std::string basename = fs::path(asmFileInfo.filename).filename().string();
    const auto gates = gatesFor(asmFileInfo);
    auto writeProbe = [&](const std::vector<uint32_t>& probeLines, bool withGates) {
      ctFile << "jprobe:" << basename
             << ":uc" << asmFileInfo.ucNumber
             << ":line";
      for (size_t i = 0; i < probeLines.size(); i++) {
        if (i > 0)
          ctFile << ",";
        ctFile << probeLines[i];
      }
      ctFile << "\n{\n";
      ctFile << "    ts_" << asmFileInfo.asmId << " = timestamp32()\n";
      // Sequential result names (_0, _1, _2, ...) become the dump keys.
      for (size_t i = 0; i < asmFileInfo.counters.size(); i++) {
        ctFile << "    _" << i << " = read_reg("
               << formatAddress(asmFileInfo.counters[i].address) << ")\n";
      }
      if (withGates) {
        for (const auto* gate : gates)
          writeLockStallGateProbeWrites(ctFile, *gate, probeLines.front());
      }
      ctFile << "}\n\n";
    };

    if (!gates.empty()) {
      for (const auto line : lines)
        writeProbe({line}, true);
    } else {
      writeProbe(lines, false);
    }
  };

  auto writeClockProbe = [&](const ASMFileInfo& asmFileInfo,
                             const std::vector<CTCounterInfo>& clockCounters,
                             const xdp::aie::dtrace::PlWtsProbe& task) {
    const std::string basename = fs::path(asmFileInfo.filename).filename().string();
    ctFile << "# PLIO clock stop @ uc" << asmFileInfo.ucNumber
           << " line " << task.line << " count " << task.stopCount << "\n";
    ctFile << "jprobe:" << basename
           << ":uc" << asmFileInfo.ucNumber
           << ":line" << task.line << "\n";
    ctFile << "{\n";
    for (const auto& ctr : clockCounters) {
      const uint64_t tileAddress = (static_cast<uint64_t>(ctr.column) << columnShift) |
                                   (static_cast<uint64_t>(ctr.row) << rowShift);
      // Counter 0 is the running-event counter. Its event-value is the count
      // at which PERF_CNT_0 fires. That event is counter 2's stop.
      const uint64_t runningEventValueAddr = tileAddress + PL_PERF_COUNTER0_EVENT_VALUE_OFFSET;
      const uint64_t clockCtrlAddr = tileAddress + PL_PERF_CTRL2_OFFSET;
      const uint64_t generateAddr = tileAddress + PL_EVENT_GENERATE_OFFSET;
      const uint32_t stopField = (PL_PERF_CNT_0 << 8) & PL_COUNTER2_STOP_MASK;

      ctFile << "    # running ceiling " << task.stopCount
             << ", counter 2 stop = PERF_CNT_0, then PL User Event 1\n";
      ctFile << "    write_reg(" << formatAddress(runningEventValueAddr) << ", 0x"
             << std::hex << std::setfill('0') << std::setw(8) << task.stopCount
             << std::dec << ")\n";
      ctFile << "    mask_write_reg(" << formatAddress(clockCtrlAddr) << ", 0x"
             << std::hex << std::setfill('0') << std::setw(8) << PL_COUNTER2_STOP_MASK
             << ", 0x" << std::setw(8) << stopField << std::dec << ")\n";
      ctFile << "    write_reg(" << formatAddress(generateAddr) << ", 0x"
             << std::hex << std::setfill('0') << std::setw(8) << PL_USER_EVENT_1
             << std::dec << ")\n";
    }
    ctFile << "}\n\n";
  };

  for (const auto& asmFileInfo : asmFileInfoList) {
    // Do not skip counterless control programs: in the timestamps-only default
    // they still carry SAVE_TIMESTAMPS lines that must become ts_ jprobes.

    std::vector<CTCounterInfo> clockCounters;
    for (const auto& ctr : asmFileInfo.counters) {
      if (ctr.metricSet == "plio_read_bandwidth" && ctr.eventType == "clock")
        clockCounters.push_back(ctr);
    }

    std::vector<xdp::aie::dtrace::PlWtsProbe> tasks;
    if (!clockCounters.empty()) {
      const auto found = tasksByUc.find(asmFileInfo.ucNumber);
      if (found == tasksByUc.end() || found->second.empty()) {
        xrt_core::message::send(severity_level::warning, "XRT",
            "AIE dtrace: no pl_wts.json entry for UC " + std::to_string(asmFileInfo.ucNumber)
            + "; the PLIO clock counter is not stopped.");
      } else {
        tasks = found->second;
        std::stable_sort(tasks.begin(), tasks.end(),
            [](const auto& a, const auto& b) { return a.line < b.line; });
        usedUc[asmFileInfo.ucNumber] = true;
      }
    }

    std::vector<uint32_t> timestampLines;
    timestampLines.reserve(asmFileInfo.timestamps.size());
    for (const auto& ts : asmFileInfo.timestamps)
      timestampLines.push_back(ts.lineNumber);
    std::sort(timestampLines.begin(), timestampLines.end());

    if (timestampLines.empty() && tasks.empty())
      continue;

    for (const auto* gate : gatesFor(asmFileInfo))
      reportLockStallGateLineMatch(*gate, asmFileInfo.ucNumber, timestampLines);

    const std::string basename = fs::path(asmFileInfo.filename).filename().string();
    ctFile << "# Probes for " << basename
           << " (columns " << asmFileInfo.colStart << "-" << asmFileInfo.colEnd << ")\n";

    // Merge the two line lists. A clock-stop line equal to a timestamp line is
    // emitted first, so the ceiling and the user event are programmed before
    // the counters are read.
    size_t timestampIndex = 0;
    size_t taskIndex = 0;
    std::vector<uint32_t> timestampRun;
    auto flushTimestampRun = [&]() {
      writeTimestampProbe(asmFileInfo, timestampRun);
      timestampRun.clear();
    };

    while (timestampIndex < timestampLines.size() || taskIndex < tasks.size()) {
      const bool clockNext = taskIndex < tasks.size() &&
          (timestampIndex >= timestampLines.size() ||
           tasks[taskIndex].line <= static_cast<int>(timestampLines[timestampIndex]));
      if (clockNext) {
        flushTimestampRun();
        writeClockProbe(asmFileInfo, clockCounters, tasks[taskIndex]);
        ++taskIndex;
      } else {
        timestampRun.push_back(timestampLines[timestampIndex]);
        ++timestampIndex;
      }
    }
    flushTimestampRun();
  }

  for (const auto& [uc, tasks] : tasksByUc) {
    (void)tasks;
    if (!usedUc.count(uc)) {
      xrt_core::message::send(severity_level::warning, "XRT",
          "AIE dtrace: pl_wts.json UC " + std::to_string(uc)
          + " does not match a control program with a PLIO clock counter.");
    }
  }
}

void AieDtraceCTWriter::writeLockStallGateProbeWrites(std::ofstream& ctFile,
                                                      const LockStallGate& gate,
                                                      uint32_t line)
{
  auto hex32 = [](uint32_t value) {
    std::stringstream ss;
    ss << "0x" << std::hex << std::setfill('0') << std::setw(8) << value;
    return ss.str();
  };

  const auto found = gate.eventValueAfterLine.find(line);
  const uint32_t threshold = (found != gate.eventValueAfterLine.end())
      ? found->second : LOCK_STALL_GATE_EVENT_VALUE_NONE;

  // Counter 2 is read above before it is reset. PERF_CNT_2 is low once counter 2 is 0
  // and holds a nonzero threshold, which is when the hold can be cleared and re-armed.
  ctFile << "    # " << gate.dmaName
         << " gate: reset counter 2, load the next PERF_CNT_2 threshold, re-arm\n";
  ctFile << "    write_reg(" << formatAddress(gate.tileAddress + CM_PERF_COUNTER0 + 8)
         << ", " << hex32(0) << ")\n";
  ctFile << "    write_reg(" << formatAddress(gate.tileAddress + CM_PERF_COUNTER2_EVENT_VALUE)
         << ", " << hex32(threshold) << ")\n";
  ctFile << "    write_reg(" << formatAddress(gate.tileAddress + CM_COMBO_EVENT_INPUTS)
         << ", " << hex32(LOCK_STALL_GATE_COMBO_INPUTS_CLEARED) << ")\n";
  ctFile << "    write_reg(" << formatAddress(gate.tileAddress + CM_COMBO_EVENT_INPUTS)
         << ", " << hex32(LOCK_STALL_GATE_COMBO_INPUTS_ARMED) << ")\n";
}

void AieDtraceCTWriter::reportLockStallGateLineMatch(const LockStallGate& gate,
                                                     int ucNumber,
                                                     const std::vector<uint32_t>& probeLines)
{
  const std::set<uint32_t> probeSet(probeLines.begin(), probeLines.end());

  std::stringstream unmatchedProbes;
  size_t numUnmatchedProbes = 0;
  for (const auto line : probeLines) {
    if (gate.eventValueAfterLine.count(line))
      continue;
    unmatchedProbes << (numUnmatchedProbes++ ? "," : "") << line;
  }

  std::stringstream unmatchedJson;
  size_t numUnmatchedJson = 0;
  for (const auto& entry : gate.eventValueAfterLine) {
    if (probeSet.count(entry.first))
      continue;
    unmatchedJson << (numUnmatchedJson++ ? "," : "") << entry.first;
  }

  if (numUnmatchedProbes > 0) {
    xrt_core::message::send(severity_level::warning, "XRT",
        "AIE dtrace: core_dma_running_cycles.json has no capture for UC "
        + std::to_string(ucNumber) + " line(s) " + unmatchedProbes.str()
        + "; the " + gate.dmaName + " gate stays open after those probes.");
  }
  if (numUnmatchedJson > 0) {
    xrt_core::message::send(severity_level::warning, "XRT",
        "AIE dtrace: core_dma_running_cycles.json asm_line(s) " + unmatchedJson.str()
        + " are not SAVE_TIMESTAMPS lines of UC " + std::to_string(ucNumber)
        + " (" + gate.dmaName + " gate); the JSON may come from a different control"
        " program.");
  }
}

std::vector<ASMFileInfo> AieDtraceCTWriter::buildAsmFileInfoList(
    const std::vector<aiebu::aiebu_assembler::op_loc>& opLocations)
{
  std::vector<ASMFileInfo> asmFileInfoList;
  std::regex filenamePattern(R"(aie_runtime_control(\d+)?\.asm)");

  for (const auto& loc : opLocations) {
    for (const auto& li : loc.line_info) {
      if (li.entries.empty())
        continue;

      const auto& fname = li.entries.front().second;
      std::smatch match;
      if (!std::regex_search(fname, match, filenamePattern))
        continue;

      auto it = std::find_if(asmFileInfoList.begin(), asmFileInfoList.end(),
          [&fname](const ASMFileInfo& a) { return a.filename == fname; });

      if (it == asmFileInfoList.end()) {
        ASMFileInfo info;
        info.filename = fname;
        info.asmId = match[1].matched ? std::stoi(match[1].str()) : 0;
        info.opLocMinCol = li.col;
        info.opLocMaxCol = li.col;
        asmFileInfoList.push_back(info);
        it = asmFileInfoList.end() - 1;
      } else {
        it->opLocMinCol = std::min(it->opLocMinCol, li.col);
        it->opLocMaxCol = std::max(it->opLocMaxCol, li.col);
      }

      for (const auto& entry : li.entries) {
        SaveTimestampInfo ts;
        ts.lineNumber = entry.first;
        ts.optionalIndex = -1;
        it->timestamps.push_back(ts);
      }
    }
  }

  if (!asmFileInfoList.empty())
    applyUcSpansFromOpLoc(asmFileInfoList);

  return asmFileInfoList;
}

bool AieDtraceCTWriter::appendBandwidthConfig(
    void* hwctx, const std::string& metricSet, uint8_t channel,
    std::vector<CTCounterInfo>& counters, std::vector<CTRegisterWrite>& beginWrites,
    const std::map<uint8_t, std::vector<uint8_t>>* plioChannels)
{
  // PLIO SOUTH-port bandwidth is driven by plip_info.json columns, not the
  // partition shim columns, so it has its own path.
  if (xdp::aie::dtrace::isPlioBandwidthMetric(metricSet))
    return appendPlioBandwidthConfig(metricSet, counters, beginWrites, plioChannels);

  auto shimColumns = getShimTileColumns(hwctx);
  if (shimColumns.empty()) {
    xrt_core::message::send(severity_level::warning, "XRT",
        "AIE dtrace: No shim columns found in partition. Skipping bandwidth counters.");
    return false;
  }

  auto bwCounters = generateBandwidthCounters(shimColumns, metricSet, channel);
  if (bwCounters.empty()) {
    xrt_core::message::send(severity_level::warning, "XRT",
        "AIE dtrace: No bandwidth counters generated");
    return false;
  }
  counters.insert(counters.end(), bwCounters.begin(), bwCounters.end());

  for (uint8_t column : shimColumns) {
    // For detailed sets, counter 0 monitors PORT_RUNNING on the channel's
    // stream-switch port, so the SS event port selection must be programmed.
    auto streamSwitchWrites = generateStreamSwitchPortConfig(column, metricSet, channel);
    beginWrites.insert(beginWrites.end(), streamSwitchWrites.begin(), streamSwitchWrites.end());

    auto perfCounterWrites = generatePerfCounterConfig(column, metricSet, channel);
    beginWrites.insert(beginWrites.end(), perfCounterWrites.begin(), perfCounterWrites.end());
  }

  return true;
}

std::vector<BandwidthCounterConfig> AieDtraceCTWriter::getPlioBandwidthCounterConfigs(
    const std::vector<uint8_t>& channels)
{
  // Slave/input south port. Counters 0 and 1 stay the first port's running and
  // stall event counts. Counter 2 is the clock counter, so a second port uses
  // counters 3 and 4. Counter 5 is the first port's Running-to-TLAST clock.
  static constexpr uint8_t portCounters[] = {0, 1, 3, 4};

  std::vector<BandwidthCounterConfig> configs;
  uint8_t used = 0;
  for (uint8_t ch : channels) {
    if (used + PLIO_COUNTERS_PER_STREAM > static_cast<uint8_t>(sizeof(portCounters)))
      break;
    uint8_t portIdx = xdp::aie::dtrace::getPlioSouthStreamPortIndex(ch);
    configs.push_back({portCounters[used], ch, portIdx, false, "input", "running"});
    configs.push_back({portCounters[used + 1], ch, portIdx, false, "input", "stalled"});
    used = static_cast<uint8_t>(used + PLIO_COUNTERS_PER_STREAM);
  }

  configs.push_back({PLIO_CLOCK_COUNTER, 0, 0, false, "input", "clock"});
  if (!channels.empty()) {
    uint8_t ch = channels.front();
    uint8_t portIdx = xdp::aie::dtrace::getPlioSouthStreamPortIndex(ch);
    configs.push_back({PLIO_RUNNING_TLAST_COUNTER, ch, portIdx, false, "input", "running_tlast"});
  }
  return configs;
}

std::vector<CTRegisterWrite> AieDtraceCTWriter::generatePlioStreamSwitchPortConfig(
    uint8_t column, const std::vector<BandwidthCounterConfig>& configs)
{
  std::vector<CTRegisterWrite> writes;
  if (configs.empty())
    return writes;

  uint64_t tileAddress = (static_cast<uint64_t>(column) << columnShift) |
                         (static_cast<uint64_t>(SHIM_ROW) << rowShift);
  uint64_t regAddr = tileAddress + STREAM_SWITCH_EVENT_PORT_SEL_OFFSET;

  // One monitor slot per stream; the "running" config is the first of each pair.
  uint32_t regValue = 0;
  size_t slot = 0;
  for (const auto& cfg : configs) {
    if (cfg.eventType != "running")
      continue;
    if (slot >= PORTS_PER_REGISTER)
      break;
    uint8_t bitOffset = static_cast<uint8_t>(slot) * 8;
    uint8_t slaveOrMaster = cfg.isMaster ? 1 : 0;
    regValue |= (static_cast<uint32_t>(cfg.dmaPortIndex) << bitOffset)
              | (static_cast<uint32_t>(slaveOrMaster) << (bitOffset + 5));
    ++slot;
  }

  CTRegisterWrite write;
  write.address = regAddr;
  write.value = regValue;
  write.comment = "PLIO SS port sel @ col " + std::to_string(column) + " (south ports)";
  writes.push_back(write);
  return writes;
}

std::vector<CTRegisterWrite> AieDtraceCTWriter::generatePlioPerfCounterConfig(
    uint8_t column, const std::vector<BandwidthCounterConfig>& configs)
{
  std::vector<CTRegisterWrite> writes;
  if (configs.empty())
    return writes;

  uint64_t tileAddress = (static_cast<uint64_t>(column) << columnShift) |
                         (static_cast<uint64_t>(SHIM_ROW) << rowShift);

  // AIE2PS shim PL stream-switch port events (per monitor slot s): base + 4*s.
  constexpr uint8_t PORT_RUNNING_BASE = 134;  // XAIE2PS_EVENTS_PL_STREAM_SWITCH_PORT_RUNNING_0
  constexpr uint8_t PORT_STALLED_BASE = 135;
  constexpr uint8_t PORT_TLAST_BASE = 136;    // XAIE2PS_EVENTS_PL_STREAM_SWITCH_PORT_TLAST_0
  auto runningEvent = [](uint8_t s) { return static_cast<uint8_t>(PORT_RUNNING_BASE + s * 4); };
  auto stalledEvent = [](uint8_t s) { return static_cast<uint8_t>(PORT_STALLED_BASE + s * 4); };
  auto tlastEvent = [](uint8_t s) { return static_cast<uint8_t>(PORT_TLAST_BASE + s * 4); };

  // Reset all six shim performance counters once. Task jprobes do not reset.
  for (uint8_t i = 0; i < NUM_SHIM_PERF_COUNTERS; ++i) {
    CTRegisterWrite write;
    write.address = tileAddress + PERF_COUNTER0_OFFSET + (i * 4);
    write.value = 0;
    write.comment = "Reset PerfCounter" + std::to_string(i) + " @ col " + std::to_string(column);
    writes.push_back(write);
  }

  // Per-pair start/stop control registers (counters 0/1, 2/3, 4/5).
  static constexpr uint64_t PERF_CTRL_STARTSTOP_OFFSET[3] = {0x00031000, 0x0003100C, 0x00031014};
  std::map<uint64_t, uint32_t> ctrlValues;

  auto setCounter = [&](uint8_t counter, uint8_t startEvent, uint8_t stopEvent) {
    uint64_t offset = PERF_CTRL_STARTSTOP_OFFSET[counter / 2];
    bool highHalf = (counter % 2) != 0;
    uint8_t startShift = highHalf ? 16 : 0;
    uint8_t stopShift  = highHalf ? 24 : 8;
    ctrlValues[offset] |= (static_cast<uint32_t>(startEvent) & 0xFF) << startShift;
    ctrlValues[offset] |= (static_cast<uint32_t>(stopEvent)  & 0xFF) << stopShift;
  };

  auto setStartOnly = [&](uint8_t counter, uint8_t startEvent) {
    uint64_t offset = PERF_CTRL_STARTSTOP_OFFSET[counter / 2];
    bool highHalf = (counter % 2) != 0;
    uint8_t startShift = highHalf ? 16 : 0;
    ctrlValues[offset] |= (static_cast<uint32_t>(startEvent) & 0xFF) << startShift;
  };

  uint8_t slot = 0;
  for (const auto& cfg : configs) {
    if (cfg.eventType == "running") {
      // Event counts: start == stop, so each port-running event increments.
      setCounter(cfg.counterNumber, runningEvent(slot), runningEvent(slot));
    }
    else if (cfg.eventType == "stalled") {
      setCounter(cfg.counterNumber, stalledEvent(slot), stalledEvent(slot));
      ++slot;
    }
    else if (cfg.eventType == "clock") {
      // Start on PL User Event 1. The jprobe sets the stop event to PERF_CNT_0
      // after writing the next running-count ceiling.
      setStartOnly(cfg.counterNumber, static_cast<uint8_t>(PL_USER_EVENT_1));
    }
    else if (cfg.eventType == "running_tlast") {
      // First south port, monitor slot 0. Counter 5 counts the combo-latched
      // "transfer in progress" level built below (SHIM_COMBO_EVENT_2): it ticks
      // every clock from the first Port Running through Port TLAST, including the
      // stall and idle cycles in between. Event-count mode (start == stop) so the
      // value advances live and can be read mid-transfer at any probe. The next
      // packet re-arms the latch, so the value sums those windows.
      setCounter(cfg.counterNumber, SHIM_COMBO_EVENT_2_EVENT, SHIM_COMBO_EVENT_2_EVENT);
    }
  }

  for (const auto& [offset, value] : ctrlValues) {
    CTRegisterWrite w;
    w.address = tileAddress + offset;
    w.value = value;
    w.comment = "PLIO PerfCtrl " + formatAddress(offset) + " @ col " + std::to_string(column);
    writes.push_back(w);
  }

  // Build the "transfer in progress" latch that counter 5 (running_tlast) counts.
  // inProgress = (Port_Running_0 OR inProgress) AND NOT Port_TLAST_0, with
  // COMBO_EVENT_2 fed back into input B as the held state:
  //   combo0 = A OR B  = Running OR held
  //   combo1 = C OR D  = TLAST
  //   combo2 = combo0 AND NOT combo1 = (Running OR held) AND NOT TLAST = inProgress
  // The latch is cleared (B = NONE) then armed (B = COMBO_EVENT_2) so it starts low and
  // does not count pre-transfer idle, mirroring the core-module lock-stall gate.
  const bool hasRunningTlast = std::any_of(configs.begin(), configs.end(),
      [](const BandwidthCounterConfig& c) { return c.eventType == "running_tlast"; });

  if (hasRunningTlast) {
    const uint32_t runningId = runningEvent(0);
    const uint32_t tlastId   = tlastEvent(0);
    const uint32_t comboControl =
        COMBO_OR | (COMBO_OR << 8) | (COMBO_AND_NOT_E2 << 16);
    const uint32_t comboInputsArmed =
        runningId
      | (static_cast<uint32_t>(SHIM_COMBO_EVENT_2_EVENT) << 8)
      | (tlastId << 16)
      | (tlastId << 24);
    const uint32_t comboInputsCleared = comboInputsArmed & ~0x0000FF00u; // B = NONE

    auto addCombo = [&](uint64_t offset, uint32_t value, const std::string& what) {
      CTRegisterWrite w;
      w.address = tileAddress + offset;
      w.value = value;
      w.comment = "PLIO combo " + what + " @ col " + std::to_string(column);
      writes.push_back(w);
    };

    addCombo(PL_COMBO_EVENT_CONTROL, comboControl,
             "control (combo0 = Running OR held, combo1 = TLAST, combo2 = combo0 AND NOT TLAST)");
    addCombo(PL_COMBO_EVENT_INPUTS, comboInputsCleared,
             "inputs (A = Port_Running_0, C/D = Port_TLAST_0, B = NONE): clear the hold");
    addCombo(PL_COMBO_EVENT_INPUTS, comboInputsArmed,
             "inputs (B = Combo_Event_2 feedback): arm the hold");
  }

  return writes;
}

bool AieDtraceCTWriter::appendPlioBandwidthConfig(
    const std::string& metricSet,
    std::vector<CTCounterInfo>& counters, std::vector<CTRegisterWrite>& beginWrites,
    const std::map<uint8_t, std::vector<uint8_t>>* plioChannels)
{
  // A profile_runs entry carries the columns it resolved. The single-configuration
  // form leaves that unset and uses the map filled at startup.
  std::map<uint8_t, std::vector<uint8_t>> fromMetadata;
  if (!plioChannels) {
    for (const auto& [tile, channels] : metadata->getConfigPlioChannels())
      fromMetadata.emplace(tile.col, channels);
    plioChannels = &fromMetadata;
  }

  if (plioChannels->empty()) {
    xrt_core::message::send(severity_level::warning, "XRT",
        "AIE dtrace: No PLIO columns configured for " + metricSet + ".");
    return false;
  }

  bool appended = false;
  std::vector<uint8_t> skippedColumns;

  for (const auto& [col, channels] : *plioChannels) {
    // plip_info.json columns are absolute; the CT file uses partition-relative columns.
    uint8_t relCol = (col >= partitionStartCol)
                   ? static_cast<uint8_t>(col - partitionStartCol) : col;
    if (relCol < designStartCol) {
      skippedColumns.push_back(relCol);
      continue;
    }

    // Metadata only stores channels that are actually declared for this column, so
    // there is no invented fallback here; just honor the configured (capped) set.
    std::vector<uint8_t> chans = channels;
    if (chans.empty())
      continue;
    if (chans.size() > MAX_PLIO_STREAM_PORTS)
      chans.resize(MAX_PLIO_STREAM_PORTS);

    auto configs = getPlioBandwidthCounterConfigs(chans);
    if (configs.empty())
      continue;

    for (const auto& cfg : configs) {
      CTCounterInfo info;
      info.column = relCol;
      info.row = SHIM_ROW;
      info.counterNumber = cfg.counterNumber;
      info.channel = cfg.channel;   // south port number
      info.module = "interface_tile";
      info.address = calculateCounterAddress(relCol, SHIM_ROW, cfg.counterNumber, "interface_tile");
      info.metricSet = metricSet;
      info.portDirection = cfg.direction;
      info.eventType = cfg.eventType;
      counters.push_back(info);
    }

    auto ssWrites = generatePlioStreamSwitchPortConfig(relCol, configs);
    beginWrites.insert(beginWrites.end(), ssWrites.begin(), ssWrites.end());

    auto pcWrites = generatePlioPerfCounterConfig(relCol, configs);
    beginWrites.insert(beginWrites.end(), pcWrites.begin(), pcWrites.end());

    appended = true;
  }

  warnColumnsLeftOfDesign("plip_info.json (" + metricSet + ")", skippedColumns, designStartCol);
  return appended;
}

void AieDtraceCTWriter::appendComputeStallTileConfig(const std::string& metricSet,
    std::vector<CTCounterInfo>& counters, std::vector<CTRegisterWrite>& beginWrites)
{
  // The first tile sits in the design's first column, where the first control program
  // reads it. It uses both modules: only control registers it fully owns are written,
  // which limits the core module to counters 2 and 3 (Performance_Control1); the four
  // individual stalls are broadcast to the memory module, whose counters 0-3 are all free
  // on AIE tiles. The listing/metadata use relative core rows, so the first core row's
  // absolute row is aie_tile_row_start.
  const uint8_t row = coreRowStart;

  struct CounterLayout {
    const char* module;
    uint8_t counterNumber;
    const char* eventType;
  };

  const CounterLayout layout[] = {
    {"aie",        2, "total"},
    {"aie",        3, "group_stall"},
    {"aie_memory", 0, "memory_stall"},
    {"aie_memory", 1, "stream_stall"},
    {"aie_memory", 2, "cascade_stall"},
    {"aie_memory", 3, "lock_stall"}
  };

  for (const auto& entry : layout) {
    CTCounterInfo info;
    info.column = designStartCol;
    info.row = row;
    info.counterNumber = entry.counterNumber;
    info.channel = 0;
    info.module = entry.module;
    info.address = calculateCounterAddress(designStartCol, row,
                                           entry.counterNumber, entry.module);
    info.metricSet = metricSet;
    info.portDirection = "";
    info.eventType = entry.eventType;
    counters.push_back(info);
  }

  auto coreWrites = generateComputeCoreConfig(designStartCol, row);
  beginWrites.insert(beginWrites.end(), coreWrites.begin(), coreWrites.end());

  auto memoryWrites = generateComputeMemoryConfig(designStartCol, row);
  beginWrites.insert(beginWrites.end(), memoryWrites.begin(), memoryWrites.end());
}

void AieDtraceCTWriter::appendLockStarvationTileConfig(const std::string& metricSet,
    std::vector<CTCounterInfo>& counters, std::vector<CTRegisterWrite>& beginWrites)
{
  // The tile above pairs its core's lock stall with its own DMA events. All four counters
  // of the first tile's memory module are already taken, and these events belong to the
  // DMA of whichever tile hosts them, so they need a tile of their own. The starvation
  // pair takes that memory module's two combos, so the backpressure pair uses the core
  // module's combos and its free counters 2 and 3.
  const uint8_t lockStarvationRow =
      static_cast<uint8_t>(coreRowStart + LOCK_STARVATION_ROW_OFFSET);

  struct CorrelationCounterLayout {
    const char* module;
    uint8_t counterNumber;
    uint8_t channel;
    const char* eventType;
  };

  const CorrelationCounterLayout lockCorrelationLayout[] = {
    {"aie_memory", 0, 0, "lock_starvation_ch0"},
    {"aie_memory", 1, 1, "lock_starvation_ch1"},
    {"aie",        2, 0, "lock_backpressure_ch0"},
    {"aie",        3, 1, "lock_backpressure_ch1"}
  };

  for (const auto& entry : lockCorrelationLayout) {
    CTCounterInfo info;
    info.column = designStartCol;
    info.row = lockStarvationRow;
    info.counterNumber = entry.counterNumber;
    info.channel = entry.channel;
    info.module = entry.module;
    info.address = calculateCounterAddress(designStartCol, lockStarvationRow,
                                           entry.counterNumber, entry.module);
    info.metricSet = metricSet;
    info.portDirection = "";
    info.eventType = entry.eventType;
    counters.push_back(info);
  }

  auto lockStarvationCoreWrites =
      generateLockStarvationCoreConfig(designStartCol, lockStarvationRow);
  beginWrites.insert(beginWrites.end(),
                     lockStarvationCoreWrites.begin(), lockStarvationCoreWrites.end());

  auto lockStarvationMemoryWrites =
      generateLockStarvationMemoryConfig(designStartCol, lockStarvationRow);
  beginWrites.insert(beginWrites.end(),
                     lockStarvationMemoryWrites.begin(), lockStarvationMemoryWrites.end());
}

void AieDtraceCTWriter::appendDmaTilesConfig(const std::string& metricSet,
    std::vector<CTCounterInfo>& counters, std::vector<CTRegisterWrite>& beginWrites)
{
  // The tiles above the first each watch one of their own DMA channels. These events
  // belong to the DMA of whichever tile hosts them, and the first tile's memory module
  // counters are all taken, so each channel gets a tile of its own. generateCT calls
  // this only when every row up to the highest offset is a core row.
  using Capture = xdp::aie::dtrace::CoreDmaRunningCapture;
  static constexpr DmaTileSpec dmaTiles[] = {
    {1, 0, CORE_DMA_S2MM_0_PORT, true,
     MEM_DMA_S2MM_0_STREAM_STARVATION_EVENT, MEM_DMA_S2MM_0_MEMORY_BACKPRESSURE_EVENT,
     "s2mm0", "stream_starvation", "memory_backpressure", &Capture::ifmRunning},
    {2, 1, CORE_DMA_S2MM_1_PORT, true,
     MEM_DMA_S2MM_1_STREAM_STARVATION_EVENT, MEM_DMA_S2MM_1_MEMORY_BACKPRESSURE_EVENT,
     "s2mm1", "stream_starvation", "memory_backpressure", &Capture::wtsRunning},
    {3, 0, CORE_DMA_MM2S_0_PORT, false,
     MEM_DMA_MM2S_0_MEMORY_STARVATION_EVENT, MEM_DMA_MM2S_0_STREAM_BACKPRESSURE_EVENT,
     "mm2s0", "memory_starvation", "stream_backpressure", &Capture::ofmRunning}
  };

  constexpr auto maxRowOffset = [](const auto& tiles) {
    uint8_t maxOffset = 0;
    for (const auto& tile : tiles)
      maxOffset = (tile.rowOffset > maxOffset) ? tile.rowOffset : maxOffset;
    return maxOffset;
  };
  static_assert(maxRowOffset(dmaTiles) + 1 == AieDtraceMetadata::DETAILED_COMPUTE_IO_BOUND_CORE_ROWS,
                "DETAILED_COMPUTE_IO_BOUND_CORE_ROWS must cover the stall tile and every DMA tile");

  const std::vector<Capture> captures = xdp::aie::dtrace::parseCoreDmaRunningJson();

  for (const auto& spec : dmaTiles) {
    const uint8_t dmaRow = static_cast<uint8_t>(coreRowStart + spec.rowOffset);
    const std::string prefix = spec.dmaName;

    const bool gated = spec.gateRunning && !captures.empty();
    if (gated)
      lockStallGates.push_back(buildLockStallGate(captures, spec.gateRunning, prefix, dmaRow));

    struct DmaCounterLayout {
      const char* module;
      uint8_t counterNumber;
      std::string eventType;
    };

    // A gated tile's counter 2 is reset at every probe, so each reading covers one
    // interval rather than the run so far.
    const DmaCounterLayout dmaLayout[] = {
      {"aie_memory", 0, prefix + "_lock_" + spec.comboNameB},
      {"aie_memory", 1, prefix + "_lock_" + spec.comboNameD},
      {"aie",        2, prefix + (gated ? "_running_per_probe" : "_running")}
    };

    for (const auto& entry : dmaLayout) {
      CTCounterInfo info;
      info.column = designStartCol;
      info.row = dmaRow;
      info.counterNumber = entry.counterNumber;
      info.channel = spec.dmaChannel;
      info.module = entry.module;
      info.address = calculateCounterAddress(designStartCol, dmaRow,
                                             entry.counterNumber, entry.module);
      info.metricSet = metricSet;
      info.portDirection = "";
      info.eventType = entry.eventType;
      counters.push_back(info);
    }

    auto dmaCoreWrites = generateDmaTileCoreConfig(designStartCol, dmaRow, spec);
    beginWrites.insert(beginWrites.end(), dmaCoreWrites.begin(), dmaCoreWrites.end());

    auto dmaMemoryWrites = generateDmaTileMemoryConfig(designStartCol, dmaRow, spec);
    beginWrites.insert(beginWrites.end(), dmaMemoryWrites.begin(), dmaMemoryWrites.end());
  }
}

LockStallGate AieDtraceCTWriter::buildLockStallGate(
    const std::vector<xdp::aie::dtrace::CoreDmaRunningCapture>& captures,
    uint64_t xdp::aie::dtrace::CoreDmaRunningCapture::* field,
    const std::string& dmaName, uint8_t row)
{
  LockStallGate gate;
  gate.dmaName = dmaName;
  gate.tileAddress = (static_cast<uint64_t>(designStartCol) << columnShift) |
                     (static_cast<uint64_t>(row) << rowShift);

  // A count of 0 has no defined PERF_CNT_2 behavior, so such an interval, like the
  // one after the last probe, gets a threshold that is never reached.
  auto threshold = [](uint64_t running) {
    return (running == 0 || running >= LOCK_STALL_GATE_EVENT_VALUE_NONE)
        ? LOCK_STALL_GATE_EVENT_VALUE_NONE : static_cast<uint32_t>(running);
  };

  // Each capture's count is for the interval that ends at its line, and counter 2 is
  // reset at every probe, so a probe loads the count of the capture after it.
  gate.beginEventValue = threshold(captures.front().*field);
  for (size_t k = 0; k < captures.size(); ++k) {
    const uint32_t next = (k + 1 < captures.size())
        ? threshold(captures[k + 1].*field) : LOCK_STALL_GATE_EVENT_VALUE_NONE;
    if (!gate.eventValueAfterLine.emplace(captures[k].asmLine, next).second) {
      xrt_core::message::send(severity_level::warning, "XRT",
          "AIE dtrace: core_dma_running_cycles.json repeats asm_line "
          + std::to_string(captures[k].asmLine) + "; the " + dmaName
          + " gate uses the first entry.");
    }
  }

  xrt_core::message::send(severity_level::info, "XRT",
      "AIE dtrace: detailed_compute_io_bound gates the " + dmaName + " lock stall with "
      + std::to_string(captures.size()) + " PERF_CNT_2 thresholds from "
      "core_dma_running_cycles.json.");
  return gate;
}

const LockStallGate* AieDtraceCTWriter::findLockStallGate(uint64_t tileAddress) const
{
  for (const auto& gate : lockStallGates) {
    if (gate.tileAddress == tileAddress)
      return &gate;
  }
  return nullptr;
}

//=============================================== L2-L2 transfers ================================================

void AieDtraceCTWriter::appendL2L2Config(
    void* hwctx,
    bool includeL2L2,
    std::vector<CTCounterInfo>& counters,
    std::vector<CTRegisterWrite>& beginWrites)
{
  if (!includeL2L2)
    return;

  if (!hwctx) {
    xrt_core::message::send(severity_level::debug, "XRT",
        "AIE dtrace: No hwctx provided for L2-L2 configuration");
    return;
  }

  const auto partition = aie::dtrace::getPartitionGeometry(hwctx);
  if (!partition.valid || partition.numCols == 0)
    return;

  const uint32_t numCols = partition.numCols;
  auto instrumentPoints = aie::dtrace::parseL2L2DesignPoints(
      profiling_runtime_config::resolveMemoryTileInputPorts());

  std::vector<uint8_t> skippedColumns;
  instrumentPoints.erase(
      std::remove_if(instrumentPoints.begin(), instrumentPoints.end(),
          [this, &skippedColumns](const aie::dtrace::L2L2InstrumentPoint& point) {
            if (point.column >= designStartCol)
              return false;
            skippedColumns.push_back(point.column);
            return true;
          }),
      instrumentPoints.end());
  warnColumnsLeftOfDesign("memory_tile_input_ports", skippedColumns, designStartCol);

  if (instrumentPoints.empty())
    return;

  auto counterPoints = aie::dtrace::getL2L2CounterPoints(numCols, instrumentPoints);
  if (counterPoints.size() != instrumentPoints.size() * 2) {
    std::stringstream l2Msg;
    l2Msg << "AIE dtrace: L2-L2 design points are invalid for this partition (partition start_col="
          << static_cast<int>(partitionStartCol) << ", num_cols=" << numCols
          << "). Check memory_tile_input_ports {column,row:dstPort} entries: column is "
          << "partition-relative (0 .. num_cols-1; 0 = partition start_col), max "
          << static_cast<int>(aie::dtrace::L2L2_MAX_DST_PATHS_PER_COLUMN)
          << "). Skipping L2-L2 CT append.";
    xrt_core::message::send(severity_level::warning, "XRT", l2Msg.str());
    return;
  }

  std::map<uint8_t, std::vector<aie::dtrace::L2L2CounterPoint>> pointsByColumn;
  for (const auto& point : counterPoints)
    pointsByColumn[point.column].push_back(point);

  for (const auto& entry : pointsByColumn) {
    auto pcWrites = generateMemtilePerfCounterConfig(entry.first, entry.second);
    beginWrites.insert(beginWrites.end(), pcWrites.begin(), pcWrites.end());
  }

  for (const auto& point : counterPoints) {
    CTCounterInfo info;
    info.column = point.column;
    info.row = point.row;
    info.counterNumber = point.counterNumber;
    info.channel = point.portIndex;
    info.module = "memory_tile";
    info.address = calculateCounterAddress(point.column, point.row, point.counterNumber,
                                           "memory_tile");
    info.metricSet = "input_ports";
    info.portDirection = "input";
    info.eventType = point.eventType;
    counters.push_back(info);
  }

  std::stringstream l2Msg;
  l2Msg << "AIE dtrace: Appending " << counterPoints.size()
        << " inter-stamp memtile L2-L2 counters to CT (partition start_col="
        << static_cast<int>(partitionStartCol) << ", num_cols=" << numCols << ")";
  xrt_core::message::send(severity_level::info, "XRT", l2Msg.str());
}
//============================================================================================================

bool AieDtraceCTWriter::appendMemTileConfig(
    void* hwctx, const std::string& metricSet, uint8_t channel,
    const std::vector<uint8_t>& requestedColumns,
    std::vector<CTCounterInfo>& counters, std::vector<CTRegisterWrite>& beginWrites)
{
  // An empty list means every mem tile column the design occupies. Those are the
  // same columns as the shim tiles, so the column discovery is shared. The list
  // comes from this inference's selection: the shared config map only describes
  // the first inference.
  std::vector<uint8_t> columns;
  if (requestedColumns.empty()) {
    columns = getShimTileColumns(hwctx);
  }
  else {
    std::vector<uint8_t> skippedColumns;
    for (const auto column : requestedColumns) {
      if (column < designStartCol)
        skippedColumns.push_back(column);
      else
        columns.push_back(column);
    }
    warnColumnsLeftOfDesign("mem tile metric " + metricSet, skippedColumns, designStartCol);
  }

  if (columns.empty()) {
    xrt_core::message::send(severity_level::warning, "XRT",
        "AIE dtrace: No mem tile columns found in partition. Skipping mem tile counters.");
    return false;
  }

  auto rows = getMemTileRows();
  if (rows.empty()) {
    xrt_core::message::send(severity_level::warning, "XRT",
        "AIE dtrace: No mem tile rows in driver config. Skipping mem tile counters.");
    return false;
  }

  auto memTileCounters = generateMemTileCounters(columns, rows, metricSet, channel);
  if (memTileCounters.empty()) {
    xrt_core::message::send(severity_level::warning, "XRT",
        "AIE dtrace: No mem tile counters generated");
    return false;
  }
  counters.insert(counters.end(), memTileCounters.begin(), memTileCounters.end());

  for (uint8_t column : columns) {
    for (uint8_t row : rows) {
      auto channelWrites = generateMemTileChannelSelectConfig(column, row, channel);
      beginWrites.insert(beginWrites.end(), channelWrites.begin(), channelWrites.end());

      auto comboWrites = generateMemTileComboConfig(column, row);
      beginWrites.insert(beginWrites.end(), comboWrites.begin(), comboWrites.end());

      auto perfWrites = generateMemTilePerfCounterConfig(column, row);
      beginWrites.insert(beginWrites.end(), perfWrites.begin(), perfWrites.end());
    }
  }

  return true;
}

//=============================================== Memtile memory conflicts ==================================

void AieDtraceCTWriter::appendMemoryConflictsConfig(
    void* hwctx,
    bool includeMemoryConflicts,
    std::vector<CTCounterInfo>& counters,
    std::vector<CTRegisterWrite>& beginWrites)
{
  if (!includeMemoryConflicts || !metadata || !metadata->isMemoryConflictsEnabled())
    return;

  if (!hwctx) {
    xrt_core::message::send(severity_level::debug, "XRT",
        "AIE dtrace: No hwctx provided for memory_conflicts configuration");
    return;
  }

  const auto partition = aie::dtrace::getPartitionGeometry(hwctx);
  if (!partition.valid || partition.numCols == 0)
    return;

  const uint32_t numCols = partition.numCols;

  std::vector<uint8_t> validMemRows;
  auto driverConfig = metadata->getAIEConfigMetadata();
  for (uint32_t i = 0; i < driverConfig.mem_num_rows; ++i)
    validMemRows.push_back(static_cast<uint8_t>(driverConfig.mem_row_start + i));

  const auto parsedTiles = aie::dtrace::parseMemoryConflictPoints(
      profiling_runtime_config::resolveMemoryTileConflictPoints());

  std::vector<uint8_t> skippedColumns;
  for (const auto& tile : parsedTiles) {
    if (!tile.allTiles && tile.column < designStartCol)
      skippedColumns.push_back(tile.column);
  }
  warnColumnsLeftOfDesign("memory_tile_conflict_points", skippedColumns, designStartCol);

  auto tiles = aie::dtrace::filterMemoryConflictTiles(designStartCol, numCols,
                                                      validMemRows, parsedTiles);
  if (tiles.empty()) {
    std::stringstream msg;
    msg << "AIE dtrace: no memory_tile_conflict_points tile is inside the design's columns "
        << "(partition start_col=" << static_cast<int>(partitionStartCol)
        << ", num_cols=" << numCols
        << ", design start column=" << static_cast<int>(designStartCol)
        << "). Memory conflicts will not be monitored.";
    xrt_core::message::send(severity_level::error, "XRT", msg.str());
    return;
  }

  for (const auto& tile : tiles) {
    auto writes = generateMemtileConflictCounterConfig(tile.column, tile.row, tile.bank);
    beginWrites.insert(beginWrites.end(), writes.begin(), writes.end());

    CTCounterInfo info;
    info.column = tile.column;
    info.row = tile.row;
    info.counterNumber = aie::dtrace::MEMORY_CONFLICT_COUNTER;
    info.channel = 0;
    info.module = "memory_tile";
    info.address = calculateCounterAddress(tile.column, tile.row,
                                           aie::dtrace::MEMORY_CONFLICT_COUNTER,
                                           "memory_tile");
    info.metricSet = "memory_conflicts";
    info.portDirection.clear();
    info.eventType = (tile.bank == aie::dtrace::ALL_MEMTILE_BANKS)
        ? "memtile_memory_conflict"
        : "memtile_memory_conflict_bank_" + std::to_string(tile.bank);
    counters.push_back(info);
  }

  std::stringstream msg;
  msg << "AIE dtrace: Appending " << tiles.size()
      << " memtile memory_conflicts counter(s) to CT (partition start_col="
      << static_cast<int>(partitionStartCol) << ", num_cols=" << numCols << ")";
  xrt_core::message::send(severity_level::info, "XRT", msg.str());
}

std::vector<CTRegisterWrite> AieDtraceCTWriter::generateMemtileConflictCounterConfig(
    uint8_t column, uint8_t row, uint8_t bank)
{
  std::vector<CTRegisterWrite> writes;

  uint64_t tileAddress = (static_cast<uint64_t>(column) << columnShift) |
                         (static_cast<uint64_t>(row) << rowShift);
  const std::string loc = "memtile (" + std::to_string(column) + ","
                        + std::to_string(row) + ")";

  CTRegisterWrite enableWrite;
  enableWrite.address = tileAddress + MEM_TILE_EVENT_GROUP_MEMORY_CONFLICT_ENABLE;
  const bool allBanks = (bank == aie::dtrace::ALL_MEMTILE_BANKS);
  enableWrite.value = allBanks ? MEM_TILE_GROUP_CONFLICT_ENABLE_MASK : (1u << bank);
  enableWrite.comment = "Event_Group_Memory_Conflict_Enable @ " + loc
                      + (allBanks ? std::string(" (banks 0-7 contribute to Group_Memory_Conflict)")
                                  : " (only bank " + std::to_string(bank)
                                      + " contributes to Group_Memory_Conflict)");
  writes.push_back(enableWrite);

  CTRegisterWrite resetWrite;
  resetWrite.address = tileAddress + MEM_TILE_BASE_OFFSET
                     + (aie::dtrace::MEMORY_CONFLICT_COUNTER * 4);
  resetWrite.value = 0;
  resetWrite.comment = "Reset memtile PerfCounter"
                     + std::to_string(aie::dtrace::MEMORY_CONFLICT_COUNTER)
                     + " @ " + loc;
  writes.push_back(resetWrite);

  // PerfCtrl3: [7:0]=Cnt4_Start, [15:8]=Cnt4_Stop, [23:16]=Cnt5_Start, [31:24]=Cnt5_Stop
  const uint32_t ev = aie::dtrace::GROUP_MEMORY_CONFLICT_EVENT;
  CTRegisterWrite ctrlWrite;
  ctrlWrite.address = tileAddress + MEM_TILE_PERF_CTRL3_OFFSET;
  ctrlWrite.value = (ev << 0) | (ev << 8);  // ctr4 start=stop=Group_Memory_Conflict; ctr5 unused
  ctrlWrite.comment = "Memtile PerfCtrl3 @ " + loc
                    + " (ctr4 = Group_Memory_Conflict event "
                    + std::to_string(ev) + ")";
  writes.push_back(ctrlWrite);

  return writes;
}
//============================================================================================================

bool AieDtraceCTWriter::generateCT(
    const std::string& outputPath,
    void* hwctx,
    const std::vector<aiebu::aiebu_assembler::op_loc>& opLocations,
    const MetricSelection& selection,
    const CTRunMetadata& runs)
{
  if (opLocations.empty()) {
    xrt_core::message::send(severity_level::debug, "XRT",
        "AIE dtrace: No op_locations provided for CT generation");
    return false;
  }

  auto asmFileInfoList = buildAsmFileInfoList(opLocations);
  if (asmFileInfoList.empty()) {
    xrt_core::message::send(severity_level::debug, "XRT",
        "AIE dtrace: No ASM files found in op_locations for CT generation");
    return false;
  }

  std::vector<CTCounterInfo> allCounters;
  std::vector<CTRegisterWrite> beginBlockWrites;
  lockStallGates.clear();

  // Both metric families can be emitted into the same CT file. Bandwidth counters live
  // on shim tiles (row 0); the core-tile metric sets live on the core and memory modules
  // of tiles in the design's first column. Memtile L2-L2 counters are appended when enabled.
  // filterCountersByColumn keys by column, so all land in the matching UC group and read
  // distinct addresses.
  if (selection.includeBandwidth)
    appendBandwidthConfig(hwctx, selection.bandwidthMetricSet, selection.bandwidthChannel,
                          allCounters, beginBlockWrites,
                          selection.plioChannels ? &*selection.plioChannels : nullptr);

  if (selection.coreMetricSet == "compute_io_bound") {
    appendComputeStallTileConfig(selection.coreMetricSet, allCounters, beginBlockWrites);
    appendLockStarvationTileConfig(selection.coreMetricSet, allCounters, beginBlockWrites);
  }
  else if (selection.coreMetricSet == "detailed_compute_io_bound") {
    // All four rows or none: the metadata normally drops the set before it gets here.
    if (coreAvailableRows < AieDtraceMetadata::DETAILED_COMPUTE_IO_BOUND_CORE_ROWS) {
      xrt_core::message::send(severity_level::debug, "XRT",
          "AIE dtrace: detailed_compute_io_bound needs "
          + std::to_string(AieDtraceMetadata::DETAILED_COMPUTE_IO_BOUND_CORE_ROWS)
          + " core rows, only " + std::to_string(coreAvailableRows)
          + " available; no core tile counters configured.");
    }
    else {
      appendComputeStallTileConfig(selection.coreMetricSet, allCounters, beginBlockWrites);
      appendDmaTilesConfig(selection.coreMetricSet, allCounters, beginBlockWrites);
    }
  }
  else if (!selection.coreMetricSet.empty())
    xrt_core::message::send(severity_level::warning, "XRT",
        "AIE dtrace: Unsupported core (aie) tile metric set '" + selection.coreMetricSet
        + "'; no core tile counters configured.");

  // L2-L2 and the per-tile mem tile metric sets both program counters 0-3, so a
  // selection carries at most one of them. Memory conflicts use counter 4.
  appendL2L2Config(hwctx, selection.includeL2L2, allCounters, beginBlockWrites);

  appendMemoryConflictsConfig(hwctx, selection.includeMemoryConflicts,
                              allCounters, beginBlockWrites);

  // Mem tile counters live on rows between the shim and the core tiles, so they land in
  // the same column-keyed UC groups as the other two families.
  if ((selection.memTileMetricSet == "output_channels_details")
      || (selection.memTileMetricSet == "mm2s_channels_details"))
    appendMemTileConfig(hwctx, selection.memTileMetricSet, selection.memTileChannel,
                        selection.memTileColumns, allCounters, beginBlockWrites);
  else if (!selection.memTileMetricSet.empty())
    xrt_core::message::send(severity_level::warning, "XRT",
        "AIE dtrace: Unsupported mem tile metric set '" + selection.memTileMetricSet
        + "'; no mem tile counters configured.");

  // No counters is not an error: with aie_dtrace=true this is the default
  // timestamps-only configuration. The CT still brackets the run with
  // ts_start/ts_end and emits a ts_ jprobe at every SAVE_TIMESTAMPS line; it
  // just carries no performance-counter reads or begin-block register writes.
  if (allCounters.empty())
    xrt_core::message::send(severity_level::info, "XRT",
        "AIE dtrace: No counters configured; writing timestamps-only CT.");

  extendLastUcToMaxConfiguredColumn(asmFileInfoList, allCounters);

  for (auto& asmFileInfo : asmFileInfoList) {
    asmFileInfo.counters = filterCountersByColumn(allCounters, asmFileInfo.colStart, asmFileInfo.colEnd);
  }

  auto beginWritesByUc = groupBeginWritesByUc(beginBlockWrites, asmFileInfoList);
  return writeCounterCTFile(asmFileInfoList, allCounters, beginWritesByUc, outputPath, runs);
}

bool AieDtraceCTWriter::generateBandwidthCT(
    const std::string& outputPath,
    void* hwctx,
    const std::vector<aiebu::aiebu_assembler::op_loc>& opLocations,
    const std::string& metricSet,
    uint8_t channel)
{
  MetricSelection selection;
  selection.includeBandwidth = true;
  selection.bandwidthMetricSet = metricSet;
  selection.bandwidthChannel = channel;

  return generateCT(outputPath, hwctx, opLocations, selection);
}

namespace {

// Start == Stop makes a performance counter accumulate the cycles its event is
// asserted. Both control registers place a counter's start event at 'startShift'
// and its stop event 8 bits higher.
uint32_t
counterEventPair(uint8_t event, unsigned startShift)
{
  return ((static_cast<uint32_t>(event) & 0x7F) << startShift) |
         ((static_cast<uint32_t>(event) & 0x7F) << (startShift + 8));
}

} // namespace

void AieDtraceCTWriter::appendBroadcastBlockConfig(
    uint64_t blockBase, const std::vector<BroadcastChannelGroup>& groups,
    const std::string& loc, uint64_t tileAddress, std::vector<CTRegisterWrite>& writes)
{
  static const char* dirNames[BCAST_NUM_DIRS] = {"south", "west", "north", "east"};

  auto addWrite = [&](uint64_t offset, uint32_t value, const std::string& what) {
    std::stringstream comment;
    comment << what << " " << loc << " (channels 0x" << std::hex << std::setfill('0')
            << std::setw(4) << value << ")";

    CTRegisterWrite w;
    w.address = tileAddress + offset;
    w.value = value;
    w.comment = comment.str();
    writes.push_back(w);
  };

  for (int dir = 0; dir < BCAST_NUM_DIRS; dir++) {
    const uint64_t dirBase = blockBase + static_cast<uint64_t>(dir) * BCAST_BLOCK_DIR_STRIDE;

    uint32_t blocked = 0;
    uint32_t opened = 0;
    for (const auto& group : groups) {
      if (group.openDir == dir)
        opened |= group.channels;
      else
        blocked |= group.channels;
    }

    if (blocked)
      addWrite(dirBase, blocked, "Block " + std::string(dirNames[dir]) + " broadcast @");
    if (opened)
      addWrite(dirBase + BCAST_BLOCK_CLR_OFFSET, opened,
               "Unblock " + std::string(dirNames[dir])
               + " broadcast (internal link to the other module) @");
  }
}

std::vector<CTRegisterWrite> AieDtraceCTWriter::generateComputeCoreConfig(
    uint8_t column, uint8_t row)
{
  std::vector<CTRegisterWrite> writes;

  uint64_t tileAddress = (static_cast<uint64_t>(column) << columnShift) |
                         (static_cast<uint64_t>(row) << rowShift);

  auto addWrite = [&](uint64_t offset, uint32_t value, const std::string& comment,
                      uint32_t mask = 0xFFFFFFFF) {
    CTRegisterWrite w;
    w.address = tileAddress + offset;
    w.value = value;
    w.comment = comment;
    w.mask = mask;
    writes.push_back(w);
  };

  std::string loc = "core (" + std::to_string(column) + "," + std::to_string(row) + ")";

  // Counter 2 measures total execution cycles via a PC range spanning all of program
  // memory, so PC_Event2/3 define that range.
  addWrite(CM_PC_EVENT0 + 8, PC_EVENT_VALID | 0,
           "PC_Event2 @ " + loc + " (total range start)");
  addWrite(CM_PC_EVENT0 + 12, PC_EVENT_VALID | (PROG_MEM_END & PC_ADDRESS_MASK),
           "PC_Event3 @ " + loc + " (total range end)");
  addWrite(CM_EVENT_GROUP_CORE_STALL_ENABLE, GROUP_CORE_STALL_MASK,
           "Group_Core_Stall_Enable @ " + loc + " (memory|stream|cascade|lock only)");

  // Only Performance_Control1 is usable here, so all four individual stalls are
  // broadcast to the memory module and counted on its own counters.
  addWrite(CM_EVENT_BROADCAST0 + 4 * STREAM_STALL_BCAST_CHANNEL, STREAM_STALL_EVENT,
           "Event_Broadcast" + std::to_string(STREAM_STALL_BCAST_CHANNEL) + " @ " + loc
           + " = stream stall");
  addWrite(CM_EVENT_BROADCAST0 + 4 * CASCADE_STALL_BCAST_CHANNEL, CASCADE_STALL_EVENT,
           "Event_Broadcast" + std::to_string(CASCADE_STALL_BCAST_CHANNEL) + " @ " + loc
           + " = cascade stall");
  addWrite(CM_EVENT_BROADCAST0 + 4 * LOCK_STALL_BCAST_CHANNEL, LOCK_STALL_EVENT,
           "Event_Broadcast" + std::to_string(LOCK_STALL_BCAST_CHANNEL) + " @ " + loc
           + " = lock stall");
  addWrite(CM_EVENT_BROADCAST0 + 4 * MEMORY_STALL_BCAST_CHANNEL, MEMORY_STALL_EVENT,
           "Event_Broadcast" + std::to_string(MEMORY_STALL_BCAST_CHANNEL) + " @ " + loc
           + " = memory stall");

  // East is the core module's internal link to the memory module; the broadcast must
  // not escape the tile in any other direction.
  appendBroadcastBlockConfig(CM_BCAST_BLOCK_BASE,
                             {{STALL_BCAST_CHANNELS, BCAST_DIR_EAST}},
                             loc, tileAddress, writes);

  addWrite(CM_PERF_COUNTER0 + 8, 0, "Reset PerfCounter2 @ " + loc);
  addWrite(CM_PERF_COUNTER0 + 12, 0, "Reset PerfCounter3 @ " + loc);

  // Performance_Ctrl1: [6:0]=Cnt2_Start, [14:8]=Cnt2_Stop, [22:16]=Cnt3_Start, [30:24]=Cnt3_Stop.
  // Performance_Control0 is never written: counter 0 there belongs to the driver's ECC
  // scrubbing, and counters programmed alongside it did not survive on hardware.
  addWrite(CM_PERF_CTRL1,
           counterEventPair(PC_RANGE_2_3_EVENT, 0) | counterEventPair(GROUP_STALL_EVENT, 16),
           "PerfCtrl1 @ " + loc
           + " (ctr2 = PC_Range_2-3 total execution cycles, ctr3 = group stall)");

  return writes;
}

std::vector<CTRegisterWrite> AieDtraceCTWriter::generateComputeMemoryConfig(
    uint8_t column, uint8_t row)
{
  std::vector<CTRegisterWrite> writes;

  uint64_t tileAddress = (static_cast<uint64_t>(column) << columnShift) |
                         (static_cast<uint64_t>(row) << rowShift);

  auto addWrite = [&](uint64_t offset, uint32_t value, const std::string& comment,
                      uint32_t mask = 0xFFFFFFFF) {
    CTRegisterWrite w;
    w.address = tileAddress + offset;
    w.value = value;
    w.comment = comment;
    w.mask = mask;
    writes.push_back(w);
  };

  std::string loc = "memory (" + std::to_string(column) + "," + std::to_string(row) + ")";

  // Blocking west as well does not stop this module observing the broadcast, it only
  // stops it re-driving the signal back into the core module's east interface.
  appendBroadcastBlockConfig(MM_BCAST_BLOCK_BASE, {{STALL_BCAST_CHANNELS, -1}},
                             loc, tileAddress, writes);

  addWrite(MM_PERF_COUNTER0 + 0, 0, "Reset PerfCounter0 @ " + loc);
  addWrite(MM_PERF_COUNTER0 + 4, 0, "Reset PerfCounter1 @ " + loc);
  addWrite(MM_PERF_COUNTER0 + 8, 0, "Reset PerfCounter2 @ " + loc);
  addWrite(MM_PERF_COUNTER0 + 12, 0, "Reset PerfCounter3 @ " + loc);

  const uint8_t memoryEvent  = MEM_BROADCAST_0_EVENT + MEMORY_STALL_BCAST_CHANNEL;
  const uint8_t streamEvent  = MEM_BROADCAST_0_EVENT + STREAM_STALL_BCAST_CHANNEL;
  const uint8_t cascadeEvent = MEM_BROADCAST_0_EVENT + CASCADE_STALL_BCAST_CHANNEL;
  const uint8_t lockEvent    = MEM_BROADCAST_0_EVENT + LOCK_STALL_BCAST_CHANNEL;

  // Performance_Control0: [6:0]=Cnt0_Start, [14:8]=Cnt0_Stop, [22:16]=Cnt1_Start, [30:24]=Cnt1_Stop.
  // All four memory module counters are free on AIE tiles, so this is a full write.
  addWrite(MM_PERF_CTRL0,
           counterEventPair(memoryEvent, 0) | counterEventPair(streamEvent, 16),
           "PerfCtrl0 @ " + loc + " (ctr0 = Broadcast"
           + std::to_string(MEMORY_STALL_BCAST_CHANNEL) + " memory stall, ctr1 = Broadcast"
           + std::to_string(STREAM_STALL_BCAST_CHANNEL) + " stream stall)");

  // Performance_Control2: [6:0]=Cnt2_Start, [14:8]=Cnt2_Stop, [22:16]=Cnt3_Start, [30:24]=Cnt3_Stop
  addWrite(MM_PERF_CTRL2,
           counterEventPair(cascadeEvent, 0) | counterEventPair(lockEvent, 16),
           "PerfCtrl2 @ " + loc + " (ctr2 = Broadcast"
           + std::to_string(CASCADE_STALL_BCAST_CHANNEL) + " cascade stall, ctr3 = Broadcast"
           + std::to_string(LOCK_STALL_BCAST_CHANNEL) + " lock stall)");

  return writes;
}

// ===========================L2L2 transfer metrics ==========================================
std::vector<CTRegisterWrite> AieDtraceCTWriter::generateMemtilePerfCounterConfig(
    uint8_t column,
    const std::vector<aie::dtrace::L2L2CounterPoint>& counterPoints)
{
  std::vector<CTRegisterWrite> writes;
  if (counterPoints.empty())
    return writes;

  const uint8_t row = counterPoints.front().row;
  uint64_t tileAddress = (static_cast<uint64_t>(column) << columnShift) |
                         (static_cast<uint64_t>(row) << rowShift);

  uint8_t counterEvents[4] = {0, 0, 0, 0};
  bool counterUsed[4] = {false, false, false, false};
  for (const auto& point : counterPoints) {
    if (point.counterNumber > 3)
      continue;
    if (point.eventType == "stalled")
      counterEvents[point.counterNumber] =
          static_cast<uint8_t>(PORT_STALLED_0_MEM_TILE_EVENT + (point.portIndex * 4));
    else
      counterEvents[point.counterNumber] =
          static_cast<uint8_t>(PORT_RUNNING_0_MEM_TILE_EVENT + (point.portIndex * 4));
    counterUsed[point.counterNumber] = true;
  }

  for (uint8_t ctr = 0; ctr < 4; ++ctr) {
    if (!counterUsed[ctr])
      continue;

    CTRegisterWrite resetWrite;
    resetWrite.address = tileAddress + MEM_TILE_BASE_OFFSET + (ctr * 4);
    resetWrite.value = 0;
    resetWrite.comment = "Reset memtile PerfCounter" + std::to_string(ctr)
                       + " @ col " + std::to_string(column);
    writes.push_back(resetWrite);
  }

  if (counterUsed[0] || counterUsed[1]) {
    CTRegisterWrite ctrlWrite;
    ctrlWrite.address = tileAddress + MEM_TILE_PERF_CTRL0_OFFSET;
    ctrlWrite.value = (static_cast<uint32_t>(counterEvents[0]) << 0)
                      | (static_cast<uint32_t>(counterEvents[0]) << 8)
                      | (static_cast<uint32_t>(counterEvents[1]) << 16)
                      | (static_cast<uint32_t>(counterEvents[1]) << 24);
    ctrlWrite.comment = "Memtile PerfCtrl0 @ col " + std::to_string(column)
                      + " (PORT_RUNNING/STALLED on dst halo ports)";
    writes.push_back(ctrlWrite);
  }

  if (counterUsed[2] || counterUsed[3]) {
    CTRegisterWrite ctrlWrite;
    ctrlWrite.address = tileAddress + MEM_TILE_PERF_CTRL1_OFFSET;
    ctrlWrite.value = (static_cast<uint32_t>(counterEvents[2]) << 0)
                      | (static_cast<uint32_t>(counterEvents[2]) << 8)
                      | (static_cast<uint32_t>(counterEvents[3]) << 16)
                      | (static_cast<uint32_t>(counterEvents[3]) << 24);
    ctrlWrite.comment = "Memtile PerfCtrl1 @ col " + std::to_string(column)
                      + " (PORT_RUNNING/STALLED on dst halo ports)";
    writes.push_back(ctrlWrite);
  }

  return writes;
}

std::vector<CTRegisterWrite> AieDtraceCTWriter::generateLockStarvationCoreConfig(
    uint8_t column, uint8_t row)
{
  std::vector<CTRegisterWrite> writes;

  uint64_t tileAddress = (static_cast<uint64_t>(column) << columnShift) |
                         (static_cast<uint64_t>(row) << rowShift);

  auto addWrite = [&](uint64_t offset, uint32_t value, const std::string& comment) {
    CTRegisterWrite w;
    w.address = tileAddress + offset;
    w.value = value;
    w.comment = comment;
    writes.push_back(w);
  };

  std::string loc = "core (" + std::to_string(column) + "," + std::to_string(row) + ")";

  // A combo event can only combine events of one module, and the DMA starvation events
  // belong to the memory module, so the lock stall has to travel there as a broadcast.
  addWrite(CM_EVENT_BROADCAST0 + 4 * LOCK_STALL_BCAST_CHANNEL, LOCK_STALL_EVENT,
           "Event_Broadcast" + std::to_string(LOCK_STALL_BCAST_CHANNEL) + " @ " + loc
           + " = lock stall");

  // The lock stall leaves east, the core module's internal link to the memory module, and
  // nowhere else. The memory backpressure pair arrives the other way and is counted here,
  // because this module's two combos are free while the memory module's are both spent on
  // the starvation pair; blocking all four directions does not stop this module observing
  // those broadcasts, it only stops it re-driving them back into the memory module.
  appendBroadcastBlockConfig(CM_BCAST_BLOCK_BASE,
                             {{STALL_BCAST_CHANNELS, BCAST_DIR_EAST},
                              {S2MM_BP_BCAST_CHANNELS, -1}},
                             loc, tileAddress, writes);

  const uint8_t ch0Blocked = CORE_BROADCAST_0_EVENT + S2MM_BP_CH0_BCAST_CHANNEL;
  const uint8_t ch1Blocked = CORE_BROADCAST_0_EVENT + S2MM_BP_CH1_BCAST_CHANNEL;

  // Combo 0 pairs inputs A and B, combo 1 pairs C and D, so the lock stall is fed in
  // twice, once against each channel's backpressure. Here the lock stall is the native
  // core event and the DMA events are the broadcasts, the reverse of the memory module.
  addWrite(CM_COMBO_EVENT_INPUTS,
           (static_cast<uint32_t>(LOCK_STALL_EVENT) & 0x7F)
             | ((static_cast<uint32_t>(ch0Blocked)  & 0x7F) << 8)
             | ((static_cast<uint32_t>(LOCK_STALL_EVENT) & 0x7F) << 16)
             | ((static_cast<uint32_t>(ch1Blocked)  & 0x7F) << 24),
           "Combo_Event_Inputs @ " + loc + " (A,C = lock stall, B = Broadcast"
           + std::to_string(S2MM_BP_CH0_BCAST_CHANNEL) + " s2mm ch0 memory backpressure, "
           + "D = Broadcast" + std::to_string(S2MM_BP_CH1_BCAST_CHANNEL)
           + " s2mm ch1 memory backpressure)");

  addWrite(CM_COMBO_EVENT_CONTROL,
           COMBO_AND | (COMBO_AND << 8),
           "Combo_Event_Control @ " + loc + " (combo0 = A AND B, combo1 = C AND D)");

  addWrite(CM_PERF_COUNTER0 + 8, 0, "Reset PerfCounter2 @ " + loc);
  addWrite(CM_PERF_COUNTER0 + 12, 0, "Reset PerfCounter3 @ " + loc);

  // Performance_Ctrl1: [6:0]=Cnt2_Start, [14:8]=Cnt2_Stop, [22:16]=Cnt3_Start, [30:24]=Cnt3_Stop.
  // Performance_Control0 is left alone here for the same reason as on the first tile.
  addWrite(CM_PERF_CTRL1,
           counterEventPair(CORE_COMBO_EVENT_0_EVENT, 0)
             | counterEventPair(CORE_COMBO_EVENT_1_EVENT, 16),
           "PerfCtrl1 @ " + loc
           + " (ctr2 = Combo_Event_0 lock stall & ch0 backpressure, "
           + "ctr3 = Combo_Event_1 lock stall & ch1 backpressure)");

  return writes;
}

std::vector<CTRegisterWrite> AieDtraceCTWriter::generateLockStarvationMemoryConfig(
    uint8_t column, uint8_t row)
{
  std::vector<CTRegisterWrite> writes;

  uint64_t tileAddress = (static_cast<uint64_t>(column) << columnShift) |
                         (static_cast<uint64_t>(row) << rowShift);

  auto addWrite = [&](uint64_t offset, uint32_t value, const std::string& comment) {
    CTRegisterWrite w;
    w.address = tileAddress + offset;
    w.value = value;
    w.comment = comment;
    writes.push_back(w);
  };

  std::string loc = "memory (" + std::to_string(column) + "," + std::to_string(row) + ")";

  // The core module counts the same lock stall against each channel's memory
  // backpressure, and a combo event cannot reach across modules either, so these two
  // memory module DMA events make the return trip as broadcasts.
  const uint8_t ch0Blocked = MEM_DMA_S2MM_0_MEMORY_BACKPRESSURE_EVENT;
  const uint8_t ch1Blocked = MEM_DMA_S2MM_0_MEMORY_BACKPRESSURE_EVENT + 1;

  addWrite(MM_EVENT_BROADCAST0 + 4 * S2MM_BP_CH0_BCAST_CHANNEL, ch0Blocked,
           "Event_Broadcast" + std::to_string(S2MM_BP_CH0_BCAST_CHANNEL) + " @ " + loc
           + " = s2mm ch0 memory backpressure");
  addWrite(MM_EVENT_BROADCAST0 + 4 * S2MM_BP_CH1_BCAST_CHANNEL, ch1Blocked,
           "Event_Broadcast" + std::to_string(S2MM_BP_CH1_BCAST_CHANNEL) + " @ " + loc
           + " = s2mm ch1 memory backpressure");

  // West is the memory module's internal link to the core module, so the backpressure
  // pair leaves that way and is blocked everywhere else; these channels reset unblocked,
  // so the other three directions have to be closed explicitly. The incoming lock stall
  // is blocked in all four directions, which stops this module re-driving it without
  // stopping it counting.
  appendBroadcastBlockConfig(MM_BCAST_BLOCK_BASE,
                             {{STALL_BCAST_CHANNELS, -1},
                              {S2MM_BP_BCAST_CHANNELS, BCAST_DIR_WEST}},
                             loc, tileAddress, writes);

  const uint8_t lockEvent  = MEM_BROADCAST_0_EVENT + LOCK_STALL_BCAST_CHANNEL;
  const uint8_t ch0Starved = MEM_DMA_S2MM_0_STREAM_STARVATION_EVENT;
  const uint8_t ch1Starved = MEM_DMA_S2MM_0_STREAM_STARVATION_EVENT + 1;

  // Combo 0 pairs inputs A and B, combo 1 pairs C and D, so the broadcast lock stall is
  // fed in twice, once against each channel's starvation.
  addWrite(MM_COMBO_EVENT_INPUTS,
           (static_cast<uint32_t>(lockEvent)  & 0x7F)
             | ((static_cast<uint32_t>(ch0Starved) & 0x7F) << 8)
             | ((static_cast<uint32_t>(lockEvent)  & 0x7F) << 16)
             | ((static_cast<uint32_t>(ch1Starved) & 0x7F) << 24),
           "Combo_Event_Inputs @ " + loc + " (A,C = Broadcast"
           + std::to_string(LOCK_STALL_BCAST_CHANNEL)
           + " lock stall, B = s2mm ch0 starvation, D = s2mm ch1 starvation)");

  // Both combos AND their pair, so each counter accumulates only the cycles where the
  // core was lock stalled while that channel was starved.
  addWrite(MM_COMBO_EVENT_CONTROL,
           COMBO_AND | (COMBO_AND << 8),
           "Combo_Event_Control @ " + loc + " (combo0 = A AND B, combo1 = C AND D)");

  addWrite(MM_PERF_COUNTER0 + 0, 0, "Reset PerfCounter0 @ " + loc);
  addWrite(MM_PERF_COUNTER0 + 4, 0, "Reset PerfCounter1 @ " + loc);

  // Performance_Control0: [6:0]=Cnt0_Start, [14:8]=Cnt0_Stop, [22:16]=Cnt1_Start, [30:24]=Cnt1_Stop.
  // Counters 2 and 3 are unused here, so Performance_Control2 is left alone.
  addWrite(MM_PERF_CTRL0,
           counterEventPair(MEM_COMBO_EVENT_0_EVENT, 0)
             | counterEventPair(MEM_COMBO_EVENT_1_EVENT, 16),
           "PerfCtrl0 @ " + loc
           + " (ctr0 = Combo_Event_0 lock stall & ch0 starvation, "
           + "ctr1 = Combo_Event_1 lock stall & ch1 starvation)");

  return writes;
}

std::vector<CTRegisterWrite> AieDtraceCTWriter::generateDmaTileCoreConfig(
    uint8_t column, uint8_t row, const DmaTileSpec& spec)
{
  std::vector<CTRegisterWrite> writes;

  uint64_t tileAddress = (static_cast<uint64_t>(column) << columnShift) |
                         (static_cast<uint64_t>(row) << rowShift);

  auto addWrite = [&](uint64_t offset, uint32_t value, const std::string& comment,
                      uint32_t mask = 0xFFFFFFFF) {
    CTRegisterWrite w;
    w.address = tileAddress + offset;
    w.value = value;
    w.comment = comment;
    w.mask = mask;
    writes.push_back(w);
  };

  std::string loc = "core (" + std::to_string(column) + "," + std::to_string(row) + ")";

  // Only monitor slot 0 is written, so the other slots keep whatever owns them.
  const uint32_t portSel = (static_cast<uint32_t>(spec.portId) & 0x1F)
                         | (spec.isMaster ? PORT_SEL_MASTER_BIT : 0);
  addWrite(STREAM_SWITCH_EVENT_PORT_SEL_OFFSET, portSel,
           "Stream_Switch_Event_Port_Selection_0 slot0 @ " + loc + " = "
           + (spec.isMaster ? "master " : "slave ") + std::to_string(spec.portId)
           + " (" + spec.dmaName + ")",
           PORT_SEL_SLOT0_MASK);

  const LockStallGate* gate = findLockStallGate(tileAddress);
  const bool gated = (gate != nullptr);

  if (gated) {
    // Counter 2 is reset before the hold is armed, so a count left over from an earlier
    // run cannot fire PERF_CNT_2 and close the gate early.
    addWrite(CM_PERF_COUNTER0 + 8, 0, "Reset PerfCounter2 @ " + loc);
    addWrite(CM_PERF_COUNTER2_EVENT_VALUE, gate->beginEventValue,
             "Performance_Counter2_Event_Value @ " + loc + " (PERF_CNT_2 threshold until the"
             " first probe)");
    addWrite(CM_COMBO_EVENT_CONTROL, LOCK_STALL_GATE_COMBO_CONTROL,
             "Combo_Event_Control @ " + loc + " (combo0 = A OR B, combo1 = C AND NOT D)");
    // The hold may come up set, so it is cleared before it is armed.
    addWrite(CM_COMBO_EVENT_INPUTS, LOCK_STALL_GATE_COMBO_INPUTS_CLEARED,
             "Combo_Event_Inputs @ " + loc + " (A = PERF_CNT_2, B = none, C = lock stall,"
             " D = Combo_Event_0): clear the hold");
    addWrite(CM_COMBO_EVENT_INPUTS, LOCK_STALL_GATE_COMBO_INPUTS_ARMED,
             "Combo_Event_Inputs @ " + loc + " (A = PERF_CNT_2, B = Combo_Event_0,"
             " C = lock stall, D = Combo_Event_0): arm the hold");
  }

  // A combo event can only combine events of one module, and the DMA events belong to
  // the memory module, so the lock stall has to travel there as a broadcast. A gated
  // tile sends combo 1 instead, which drops to low from PERF_CNT_2 until the next probe.
  addWrite(CM_EVENT_BROADCAST0 + 4 * LOCK_STALL_BCAST_CHANNEL,
           gated ? CORE_COMBO_EVENT_1_EVENT : LOCK_STALL_EVENT,
           "Event_Broadcast" + std::to_string(LOCK_STALL_BCAST_CHANNEL) + " @ " + loc
           + (gated ? " = Combo_Event_1 (gated lock stall)" : " = lock stall"));

  appendBroadcastBlockConfig(CM_BCAST_BLOCK_BASE,
                             {{STALL_BCAST_CHANNELS, BCAST_DIR_EAST}},
                             loc, tileAddress, writes);

  if (!gated)
    addWrite(CM_PERF_COUNTER0 + 8, 0, "Reset PerfCounter2 @ " + loc);

  // Performance_Ctrl1: [6:0]=Cnt2_Start, [14:8]=Cnt2_Stop. Counter 3 is unused here.
  // Performance_Control0 is left alone here for the same reason as on the first tile.
  addWrite(CM_PERF_CTRL1,
           counterEventPair(CORE_PORT_RUNNING_0_EVENT, 0),
           "PerfCtrl1 @ " + loc + " (ctr2 = Port_Running_0, " + spec.dmaName + ")",
           CM_PERF_CTRL1_CTR2_MASK);

  return writes;
}

std::vector<CTRegisterWrite> AieDtraceCTWriter::generateDmaTileMemoryConfig(
    uint8_t column, uint8_t row, const DmaTileSpec& spec)
{
  std::vector<CTRegisterWrite> writes;

  uint64_t tileAddress = (static_cast<uint64_t>(column) << columnShift) |
                         (static_cast<uint64_t>(row) << rowShift);

  auto addWrite = [&](uint64_t offset, uint32_t value, const std::string& comment,
                      uint32_t mask = 0xFFFFFFFF) {
    CTRegisterWrite w;
    w.address = tileAddress + offset;
    w.value = value;
    w.comment = comment;
    w.mask = mask;
    writes.push_back(w);
  };

  std::string loc = "memory (" + std::to_string(column) + "," + std::to_string(row) + ")";
  const std::string dma = spec.dmaName;

  // The incoming lock stall broadcast is blocked in all four directions, which stops
  // this module re-driving it without stopping it counting.
  appendBroadcastBlockConfig(MM_BCAST_BLOCK_BASE, {{STALL_BCAST_CHANNELS, -1}},
                             loc, tileAddress, writes);

  const uint8_t lockEvent = MEM_BROADCAST_0_EVENT + LOCK_STALL_BCAST_CHANNEL;

  // Combo 0 pairs inputs A and B, combo 1 pairs C and D, so the broadcast lock stall is
  // fed in twice, once against each of the channel's DMA events.
  addWrite(MM_COMBO_EVENT_INPUTS,
           (static_cast<uint32_t>(lockEvent) & 0x7F)
             | ((static_cast<uint32_t>(spec.comboEventB) & 0x7F) << 8)
             | ((static_cast<uint32_t>(lockEvent) & 0x7F) << 16)
             | ((static_cast<uint32_t>(spec.comboEventD) & 0x7F) << 24),
           "Combo_Event_Inputs @ " + loc + " (A,C = Broadcast"
           + std::to_string(LOCK_STALL_BCAST_CHANNEL) + " lock stall, B = " + dma + " "
           + spec.comboNameB + ", D = " + dma + " " + spec.comboNameD + ")");

  // Both combos AND their pair, so each counter accumulates only the cycles where the
  // core was lock stalled while that DMA event was asserted.
  addWrite(MM_COMBO_EVENT_CONTROL,
           COMBO_AND | (COMBO_AND << 8),
           "Combo_Event_Control @ " + loc + " (combo0 = A AND B, combo1 = C AND D)");

  addWrite(MM_PERF_COUNTER0 + 0, 0, "Reset PerfCounter0 @ " + loc);
  addWrite(MM_PERF_COUNTER0 + 4, 0, "Reset PerfCounter1 @ " + loc);

  // Performance_Control0: [6:0]=Cnt0_Start, [14:8]=Cnt0_Stop, [22:16]=Cnt1_Start, [30:24]=Cnt1_Stop.
  addWrite(MM_PERF_CTRL0,
           counterEventPair(MEM_COMBO_EVENT_0_EVENT, 0)
             | counterEventPair(MEM_COMBO_EVENT_1_EVENT, 16),
           "PerfCtrl0 @ " + loc + " (ctr0 = Combo_Event_0 lock stall & " + dma + " "
           + spec.comboNameB + ", ctr1 = Combo_Event_1 lock stall & " + dma + " "
           + spec.comboNameD + ")");

  return writes;
}

namespace {

// The mem tile module's performance control and combo input registers both use 8-bit
// event fields, unlike the 7-bit fields of the core and memory modules.
uint32_t
memTileCounterEventPair(uint8_t event, unsigned startShift)
{
  return (static_cast<uint32_t>(event) << startShift)
       | (static_cast<uint32_t>(event) << (startShift + 8));
}

} // namespace

std::vector<uint8_t> AieDtraceCTWriter::getMemTileRows()
{
  std::vector<uint8_t> rows;

  // Only the first mem tile row is instrumented, even on parts with several. Every row
  // costs another five counter reads at every probe point, and the first row is the one
  // the L2-L2 metric also measures, so the two stay comparable.
  auto driverConfig = metadata->getAIEConfigMetadata();
  if (driverConfig.mem_num_rows > 0)
    rows.push_back(driverConfig.mem_row_start);

  return rows;
}

std::vector<CTRegisterWrite> AieDtraceCTWriter::generateMemTileChannelSelectConfig(
    uint8_t column, uint8_t row, uint8_t channel)
{
  std::vector<CTRegisterWrite> writes;

  uint64_t tileAddress = (static_cast<uint64_t>(column) << columnShift) |
                         (static_cast<uint64_t>(row) << rowShift);

  // Selector 0 carries the channel, so every DMA_MM2S_SEL0_* event on this tile refers
  // to it. The S2MM selectors and MM2S_SEL1 go to zero: this metric owns the register
  // for the duration of the run and uses neither.
  CTRegisterWrite w;
  w.address = tileAddress + MT_DMA_EVENT_CHANNEL_SEL;
  w.value = static_cast<uint32_t>(channel) << MT_DMA_CHANNEL_SEL_MM2S_SEL0_SHIFT;
  w.comment = "DMA_Event_Channel_Selection @ memtile (" + std::to_string(column) + ","
            + std::to_string(row) + ") (mm2s sel0 = ch" + std::to_string(channel) + ")";
  writes.push_back(w);

  return writes;
}

std::vector<CTRegisterWrite> AieDtraceCTWriter::generateMemTileComboConfig(
    uint8_t column, uint8_t row)
{
  std::vector<CTRegisterWrite> writes;

  uint64_t tileAddress = (static_cast<uint64_t>(column) << columnShift) |
                         (static_cast<uint64_t>(row) << rowShift);

  auto addWrite = [&](uint64_t offset, uint32_t value, const std::string& comment) {
    CTRegisterWrite w;
    w.address = tileAddress + offset;
    w.value = value;
    w.comment = comment;
    writes.push_back(w);
  };

  std::string loc = "memtile (" + std::to_string(column) + "," + std::to_string(row) + ")";

  // Combo 0 pairs inputs A and B, combo 1 pairs C and D. The lock stall is fed into both
  // A and B so combo 0 reduces to the lock stall itself, leaving C and D free for the
  // two events it has to be measured against.
  addWrite(MT_COMBO_EVENT_INPUTS,
           static_cast<uint32_t>(MT_DMA_MM2S_SEL0_STALLED_LOCK_EVENT)
             | (static_cast<uint32_t>(MT_DMA_MM2S_SEL0_STALLED_LOCK_EVENT) << 8)
             | (static_cast<uint32_t>(MT_DMA_MM2S_SEL0_MEMORY_STARVATION_EVENT) << 16)
             | (static_cast<uint32_t>(MT_DMA_MM2S_SEL0_STREAM_BACKPRESSURE_EVENT) << 24),
           "Combo_Event_Inputs @ " + loc + " (A,B = mm2s lock stall, "
           + "C = mm2s memory starvation, D = mm2s stream backpressure)");

  // Combo 2 recombines the first two results, and the driver fixes its operands as
  // Event1 = combo 0 and Event2 = combo 1, so AND NOT lands the right way round.
  addWrite(MT_COMBO_EVENT_CONTROL,
           COMBO_AND | (COMBO_OR << 8) | (COMBO_AND_NOT_E2 << 16),
           "Combo_Event_Control @ " + loc + " (combo0 = A AND B = lock stall, "
           + "combo1 = C OR D = starvation or backpressure, "
           + "combo2 = combo0 AND NOT combo1)");

  return writes;
}

std::vector<CTRegisterWrite> AieDtraceCTWriter::generateMemTilePerfCounterConfig(
    uint8_t column, uint8_t row)
{
  std::vector<CTRegisterWrite> writes;

  uint64_t tileAddress = (static_cast<uint64_t>(column) << columnShift) |
                         (static_cast<uint64_t>(row) << rowShift);

  auto addWrite = [&](uint64_t offset, uint32_t value, const std::string& comment) {
    CTRegisterWrite w;
    w.address = tileAddress + offset;
    w.value = value;
    w.comment = comment;
    writes.push_back(w);
  };

  std::string loc = "memtile (" + std::to_string(column) + "," + std::to_string(row) + ")";

  for (uint8_t i = 0; i < MT_NUM_PERF_COUNTERS; ++i)
    addWrite(MT_PERF_COUNTER0 + 4 * i, 0,
             "Reset PerfCounter" + std::to_string(i) + " @ " + loc);

  // Performance_Control0: [7:0]=Cnt0_Start, [15:8]=Cnt0_Stop, [23:16]=Cnt1_Start,
  // [31:24]=Cnt1_Stop. Start == Stop makes each counter accumulate the cycles its event
  // is asserted, the same convention aie_profile uses for its stall metric sets.
  addWrite(MT_PERF_CTRL0,
           memTileCounterEventPair(MT_DMA_MM2S_SEL0_MEMORY_STARVATION_EVENT, 0)
             | memTileCounterEventPair(MT_DMA_MM2S_SEL0_STREAM_BACKPRESSURE_EVENT, 16),
           "PerfCtrl0 @ " + loc + " (ctr0 = memory starvation, ctr1 = stream backpressure)");

  // Performance_Control1 holds counters 2 and 3 on a mem tile, not Performance_Control2.
  // Counter 3 is left unprogrammed.
  addWrite(MT_PERF_CTRL1,
           memTileCounterEventPair(MT_COMBO_EVENT_2_EVENT, 0),
           "PerfCtrl1 @ " + loc
           + " (ctr2 = Combo_Event_2 lock stall excluding starvation and backpressure)");

  return writes;
}

std::vector<CTCounterInfo> AieDtraceCTWriter::generateMemTileCounters(
    const std::vector<uint8_t>& columns, const std::vector<uint8_t>& rows,
    const std::string& metricSet, uint8_t channel)
{
  std::vector<CTCounterInfo> counters;

  struct MemTileCounterLayout {
    uint8_t counterNumber;
    const char* eventType;
  };

  // The labels are what vaianalyze keys on to tell the three apart within an interval.
  const MemTileCounterLayout layout[] = {
    {0, "memtile_memory_starvation"},
    {1, "memtile_stream_backpressure"},
    {2, "memtile_lock_excl"}
  };

  for (uint8_t column : columns) {
    for (uint8_t row : rows) {
      for (const auto& entry : layout) {
        CTCounterInfo info;
        info.column = column;
        info.row = row;
        info.counterNumber = entry.counterNumber;
        info.channel = channel;
        info.module = "memory_tile";
        info.address = calculateCounterAddress(column, row, entry.counterNumber,
                                               "memory_tile");
        info.metricSet = metricSet;
        // MM2S moves data out of the tile, so the direction is genuinely output. Consumers
        // that read direction as a DDR read or write must gate on the module being a shim
        // tile rather than on the direction alone.
        info.portDirection = "output";
        info.eventType = entry.eventType;
        counters.push_back(info);
      }
    }
  }

  return counters;
}

} // namespace xdp

