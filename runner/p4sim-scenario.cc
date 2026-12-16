/*
 * Copyright (c) 2026 TU Dresden
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Authors: Mingyu Ma <mingyu.ma@tu-dresden.de>
 */

/**
 * p4sim-scenario: run a P4sim experiment from a scenario file (doc/scenario.md).
 *
 *   ./ns3 run "p4sim-scenario --file=hello.json"
 *
 * The file is JSON. python/p4sim_scenario.py runs a YAML file through this
 * program. Exit status: 0 when the scenario ran, 1 for a mistake in the
 * scenario, 2 for a mistake on the command line, 3 when the scenario ran and a
 * check of its key expect does not hold.
 */

#include "ns3/command-line.h"
#include "ns3/p4-scenario.h"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <vector>

using namespace ns3;

namespace
{

/// A count for the table; "-" where the application does not count
std::string
Count(int64_t value)
{
    return value < 0 ? "-" : std::to_string(value);
}

/// The median and the 99th percentile of \p values (nearest rank) for the table; "-" for none
std::pair<std::string, std::string>
MedianAnd99(std::vector<double> values, int precision)
{
    if (values.empty())
    {
        return {"-", "-"};
    }
    std::sort(values.begin(), values.end());
    auto at = [&values, precision](double p) {
        auto rank = int64_t(std::ceil(p / 100 * values.size()));
        std::ostringstream text;
        text << std::fixed << std::setprecision(precision)
             << values[std::clamp<int64_t>(rank - 1, 0, values.size() - 1)];
        return text.str();
    };
    return {at(50), at(99)};
}

} // namespace

int
main(int argc, char* argv[])
{
    // Each line at once, also into a pipe: p4sim_scenario.py passes the output on
    std::cout << std::unitbuf;

    std::string file;
    std::string base;
    std::string out;
    bool check = false;

    CommandLine cmd(__FILE__);
    cmd.Usage("Run a P4sim experiment from a scenario file (doc/scenario.md of p4sim-tools).\n"
              "The file is JSON; python/p4sim_scenario.py runs YAML files.");
    cmd.AddValue("file", "The scenario file (JSON)", file);
    cmd.AddValue("base",
                 "The folder that relative paths in the file start from (default: the folder "
                 "of the file)",
                 base);
    cmd.AddValue("out", "The folder of the results (default: output.dir of the file)", out);
    cmd.AddValue("check", "Only read and check the file", check);
    cmd.Parse(argc, argv);
    if (file.empty())
    {
        std::cerr << "p4sim-scenario: no scenario file; run it with --file=<scenario.json>\n";
        return 2;
    }

    P4Scenario scenario;
    try
    {
        if (!out.empty())
        {
            scenario.SetOutputDir(out);
        }
        scenario.Load(file, base);
        std::cout << "scenario " << scenario.GetName() << ": " << scenario.GetSwitches().size()
                  << " switches, " << scenario.GetHosts().size() << " hosts, "
                  << scenario.GetLinks().size() << " links, " << scenario.GetApplications().size()
                  << " applications, "
                  << (scenario.GetStreams().empty()
                          ? ""
                          : std::to_string(scenario.GetStreams().size()) + " streams, ")
                  << (scenario.GetWorkloads().empty()
                          ? ""
                          : std::to_string(scenario.GetWorkloads().size()) + " workloads, ")
                  << scenario.GetStopTime().GetSeconds() << " s"
                  << (scenario.GetThreads() > 0
                          ? ", " + std::to_string(scenario.GetThreads()) + " threads"
                          : "")
                  << " (P4sim " << P4Scenario::GetP4simVersion() << ")\n";
        if (check)
        {
            std::cout << "the scenario is valid\n";
            return 0;
        }
        scenario.Build();
        scenario.Run();
    }
    catch (const P4ScenarioError& error)
    {
        std::cerr << "p4sim-scenario: " << file << ": " << error.what() << "\n";
        return 1;
    }

    const auto& apps = scenario.GetApplications();
    const auto& results = scenario.GetAppResults();
    if (!apps.empty())
    {
        std::cout << "\n  #  application                       sent  received      lost\n";
        for (uint32_t i = 0; i < apps.size(); i++)
        {
            std::string name =
                apps[i].type + " " + apps[i].host + (apps[i].to.empty() ? "" : " -> " + apps[i].to);
            std::cout << std::setw(3) << i << "  " << std::left << std::setw(30) << name
                      << std::right << std::setw(9) << Count(results[i].txPackets) << std::setw(10)
                      << Count(results[i].rxPackets) << std::setw(10) << Count(results[i].lost)
                      << "\n";
        }
    }
    const auto& streams = scenario.GetStreams();
    const auto& streamResults = scenario.GetStreamResults();
    if (!streams.empty())
    {
        std::cout
            << "\n  #  stream                            sent  received      lost   delay (us)\n";
        for (uint32_t i = 0; i < streams.size(); i++)
        {
            const auto& result = streamResults[i];
            std::string name = streams[i].name + " " + streams[i].from +
                               (streams[i].to.empty() ? "" : " -> " + streams[i].to);
            std::ostringstream delay;
            if (result.rxPackets > 0)
            {
                delay << std::fixed << std::setprecision(1)
                      << result.delaySum / double(result.rxPackets) / 1000;
            }
            std::cout << std::setw(3) << i << "  " << std::left << std::setw(30) << name
                      << std::right << std::setw(9) << result.txPackets << std::setw(10)
                      << result.rxPackets << std::setw(10)
                      << int64_t(result.txPackets) - int64_t(result.rxPackets) << std::setw(13)
                      << (result.rxPackets > 0 ? delay.str() : "-") << "\n";
        }
    }
    const auto& workloads = scenario.GetWorkloads();
    if (!workloads.empty())
    {
        // Per workload: its flows, those that finished, and the median and 99th
        // percentile of the FCT and the slowdown of those
        const auto& flows = scenario.GetWorkloadFlows();
        const auto& flowResults = scenario.GetWorkloadFlowResults();
        std::cout << "\n  #  workload                          flows  finished   FCT median (us)"
                     "      p99   slowdown median      p99\n";
        for (uint32_t w = 0; w < workloads.size(); w++)
        {
            uint64_t count = 0;
            std::vector<double> fct;
            std::vector<double> slowdown;
            for (uint32_t i = 0; i < flows.size(); i++)
            {
                if (flows[i].workload != w)
                {
                    continue;
                }
                count++;
                if (flowResults[i].endNs >= 0)
                {
                    double ns = flowResults[i].endNs - flows[i].start.GetNanoSeconds();
                    fct.push_back(ns / 1000);
                    slowdown.push_back(ns / flows[i].idealNs);
                }
            }
            auto [fctMedian, fct99] = MedianAnd99(fct, 1);
            auto [slowdownMedian, slowdown99] = MedianAnd99(slowdown, 2);
            std::cout << std::setw(3) << w << "  " << std::left << std::setw(30)
                      << workloads[w].name << std::right << std::setw(9) << count << std::setw(10)
                      << fct.size() << std::setw(18) << fctMedian << " " << std::setw(8) << fct99
                      << std::setw(18) << slowdownMedian << " " << std::setw(8) << slowdown99
                      << "\n";
        }
    }
    std::cout << "\nresults in " << scenario.GetOutputDir() << ":";
    for (const auto& name : scenario.GetOutputFiles())
    {
        std::cout << " " << name;
    }
    std::cout << "\n";

    const auto& checks = scenario.GetExpectResults();
    if (checks.empty())
    {
        return 0;
    }
    uint32_t hold = 0;
    for (const auto& check : checks)
    {
        hold += check.holds ? 1 : 0;
    }
    std::cout << "expect: " << hold << " of " << checks.size() << " checks hold\n";
    for (const auto& check : checks)
    {
        if (!check.holds)
        {
            std::cout << "  " << check.what << ": " << check.reason << "\n";
        }
    }
    return hold == checks.size() ? 0 : 3;
}
