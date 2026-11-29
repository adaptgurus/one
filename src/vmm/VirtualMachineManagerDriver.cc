/* -------------------------------------------------------------------------- */
/* Copyright 2002-2026, OpenNebula Project, OpenNebula Systems                */
/*                                                                            */
/* Licensed under the Apache License, Version 2.0 (the "License"); you may    */
/* not use this file except in compliance with the License. You may obtain    */
/* a copy of the License at                                                   */
/*                                                                            */
/* http://www.apache.org/licenses/LICENSE-2.0                                 */
/*                                                                            */
/* Unless required by applicable law or agreed to in writing, software        */
/* distributed under the License is distributed on an "AS IS" BASIS,          */
/* WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.   */
/* See the License for the specific language governing permissions and        */
/* limitations under the License.                                             */
/* -------------------------------------------------------------------------- */

#include "OneDRSSharedSecurity.h"
#include "VirtualMachineManagerDriver.h"
#include "NebulaLog.h"
#include "LifeCycleManager.h"

#include "Nebula.h"
#include "NebulaUtil.h"
#include <sstream>

using namespace std;


VirtualMachineManagerDriver::VirtualMachineManagerDriver(
        const string             &mad_location,
        const map<string, string> &attrs):
    Driver(),
    driver_conf(true),
    keep_snapshots(false),
    cold_nic_attach(false),
    live_resize(false),
    support_shareable_(false)
{
    char *          error_msg = nullptr;
    const char *    cfile;
    string          file;
    int             rc;

    auto it = attrs.find("DEFAULT");

    if ( it != attrs.end() )
    {
        if (it->second[0] != '/') //Look in ONE_LOCATION/etc or in "/etc/one"
        {
            Nebula& nd = Nebula::instance();

            file  = nd.get_defaults_location() + it->second;
            cfile = file.c_str();
        }
        else //Absolute Path
        {
            cfile = it->second.c_str();
        }

        rc = driver_conf.parse(cfile, &error_msg);

        if ( rc != 0 )
        {
            ostringstream   oss;

            if ( error_msg != nullptr )
            {
                oss << "Error loading driver configuration file " << cfile <<
                    " : " << error_msg;

                free(error_msg);
            }
            else
            {
                oss << "Error loading driver configuration file " << cfile;
            }

            NebulaLog::log("VMM", Log::ERROR, oss);
        }
    }

    // -------------------------------------------------------------------------
    // Copy the configuration attributes to driver conf
    // -------------------------------------------------------------------------
    for (it=attrs.begin(); it != attrs.end(); ++it)
    {
        driver_conf.replace(it->first, it->second);
    }

    // -------------------------------------------------------------------------
    // Parse KEEP_SNAPSHOTS
    // -------------------------------------------------------------------------
    driver_conf.get("KEEP_SNAPSHOTS", keep_snapshots);

    // -------------------------------------------------------------------------
    // Parse COLD_NIC_ATTACH
    // -------------------------------------------------------------------------
    driver_conf.get("COLD_NIC_ATTACH", cold_nic_attach);

    driver_conf.get("LIVE_RESIZE", live_resize);

    driver_conf.get("SUPPORT_SHAREABLE", support_shareable_);

    string name, exec, args;
    driver_conf.get("NAME", name);
    driver_conf.get("EXECUTABLE", exec);
    driver_conf.get("ARGUMENTS", args);
    int  threads;

    driver_conf.get("THREADS", threads);

    //NebulaLog::info("DrM", "Loading driver: " + name);

    if (exec.empty())
    {
        NebulaLog::error("VMM", "\tEmpty executable for driver: " + name);
        return;
    }

    if (exec[0] != '/') //Look in ONE_LOCATION/lib/mads or in "/usr/lib/one/mads"
    {
        exec = mad_location + exec;
    }

    if (access(exec.c_str(), F_OK) != 0)
    {
        NebulaLog::error("VMM", "File not exists: " + exec);
    }

    cmd_(exec);
    arg_(args);
    concurency_(threads);
}


bool VirtualMachineManagerDriver::fenced_recovery_security_supported(
        const VirtualMachine* vm, const Host* host, const Cluster* cluster,
        std::string& error) const
{
    if (!vm || !host || !cluster)
    { error = "Fenced recovery security-state context is incomplete"; return false; }
    const auto shared = one_drs_shared_security::security_supported(*vm, host->get_oid(), error);
    if (shared != one_drs_shared_security::ABSENT)
        return shared == one_drs_shared_security::PRESENT;
    const auto refuse = [&error](const std::string& detail)
    {
        error = "Fenced recovery requires verified durable security-state custody: " + detail;
        return false;
    };
    const auto os = vm->get_template_attribute("OS");
    if (!os || !one_util::icasecmp(os->vector_value("FIRMWARE"), "BIOS"))
        return refuse("only explicit BIOS firmware is currently qualified; implicit or UEFI/NVRAM state is unsupported");
    std::string model, default_raw;
    bool secure = false;
    get_attribute(vm, host, cluster, "TPM", "MODEL", model);
    get_attribute(vm, host, cluster, "OS", "FIRMWARE_SECURE", secure);
    get_attribute(nullptr, host, cluster, "RAW", default_raw);
    if (!model.empty() || secure || !default_raw.empty())
        return refuse("effective TPM, Secure Boot or custom domain defaults are not bound to a durable state proof");
    std::vector<VectorAttribute*> raw;
    vm->get_template_attribute("RAW", raw);
    for (const auto item : raw)
        if (!item->vector_value("DATA").empty())
            return refuse("custom VM domain state is not bound to a durable state proof");
    for (const auto field : {"LAYERSENTRY_SECURITY_STATE_VERSION", "TPM_STATE"})
    {
        std::string value;
        vm->get_user_template_attribute(field, value);
        if (!value.empty()) return refuse("caller security-state metadata is not native recovery authority");
    }
    error.clear();
    return true;
}
