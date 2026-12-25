#pragma once

#include <string>
#include <vector>
#include <utility>
#include <nlohmann/json.hpp>
#include "MiningCommon.h"
#include "treeminer/IFindJournal.h"

treeminer::IFindJournal::Counts refreshJournalCounts(treeminer::IFindJournal& journal);
std::size_t queuedFindCount();
nlohmann::json miningReadinessJson(const MiningHealth& health);

std::string getGpuStatsJson();
nlohmann::json getMinerDashboardData();
nlohmann::json getStatData();
void UploadDataPeriodically(int uploadPeriod);
