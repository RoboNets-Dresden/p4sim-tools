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

#include <iomanip>
#include <iostream>
#include <sstream>

using namespace ns3;

namespace
{

/// A count for the table; "-" where the application does not count
std::string
Count(int64_t value)
{
    return value < 0 ? "-" : std::to_string(value);
}

} // namespace

int
main(int argc, char* argv[])
{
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
