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

#ifndef PLAN_H_
#define PLAN_H_

#include "ObjectSQL.h"
#include "ObjectXML.h"
#include "OneDRSAdmission.h"

// State of the plan and also state of individual action
enum PlanState
{
    NONE     = -1,
    READY    = 0,
    APPLYING = 1,
    DONE     = 2,
    ERROR    = 3,
    TIMEOUT  = 4
};

struct OneDRSPlanRequest
{
    std::string nonce, action, state, template_sha256, base_plan_sha256;
    std::string plan_generation, error, instance;
    long long started_at = 0;
    bool present() const { return !nonce.empty(); }
    bool generating() const { return present() && state == "GENERATING"; }
    std::string to_xml() const;
};

class PlanAction
{
public:
    std::string to_xml() const;

    int from_xml_node(const xmlNodePtr node, int hint_id);

    int id() const
    {
        return _id;
    }

    PlanState state() const
    {
        return _state;
    }

    void state(PlanState state)
    {
        _state = state;
    }

    int vm_id() const
    {
        return _vm_id;
    }

    int host_id() const
    {
        return _host_id;
    }

    const std::string& eligibility_sha256() const { return _eligibility_sha256; }

    int ds_id() const
    {
        return _ds_id;
    }

    const std::string& operation() const
    {
        return _operation;
    }

    const std::vector<std::pair<int, int>>& nics() const
    {
        return _nics;
    }

    time_t timestamp() const
    {
        return _timestamp;
    }

    void timestamp(time_t t)
    {
        _timestamp = t;
    }

private:
    std::string _operation;
    std::string _eligibility_sha256;

    PlanState _state = PlanState::READY;

    int _id   = -1;

    int _vm_id   = -1;
    int _host_id = -1;
    int _ds_id   = -1;

    time_t _timestamp = 0;

    // Nics in the format <nic_id, network_id>
    std::vector<std::pair<int, int>> _nics;
};

/**
 *  The Plan class,
 *  It represents planned VM deployment or optimization actions
 */
class Plan : public ObjectSQL, public ObjectXML
{
public:
    Plan() = default;

    /**
     * Constructor for the Plan.
     * @param cid Cluster ID of associated cluster. -1 for global plan
     */
    Plan(int cid):_cid(cid) {};

    ~Plan()
    {
        if (!ro && _mutex != nullptr)
        {
            _mutex->unlock();
        }
    };

    /**
     * Print the Plan into a string in XML format.
     *  @return generated string
     */
    std::string to_xml() const;

    /** Native content identity and per-generated-plan lifecycle identity. */
    std::string sha256() const;
    const std::string& generation() const { return _generation; }
    const std::string& template_sha256() const { return _template_sha256; }
    const one_drs_admission::Proof& admission_proof() const { return _admission_proof; }
    bool renew_generation();
    const OneDRSPlanRequest& request() const { return _request; }
    bool has_request() const { return _request.present(); }
    bool generating() const { return _request.generating(); }
    std::string visible_sha256() const
    { return _state != PlanState::NONE || has_request() ? sha256() : ""; }
    const std::string& response_nonce() const { return _response_nonce; }
    const std::string& response_error() const { return _response_error; }
    const std::string& explicit_move_nonce() const { return _explicit_move_nonce; }
    bool explicit_move_live() const { return _explicit_move_live; }
    // Internal checked owner only. Ordinary APPLY cannot authorize this plan.
    bool start_explicit_move(const std::string& nonce, bool live, std::string& error);
    void begin_generate(const std::string& nonce, const std::string& policy,
                        const std::string& base, const std::string& instance);
    bool accept_generated(const Plan& response);
    void generation_error(const std::string& reason);
    void reject_ready(const std::string& nonce, const std::string& policy,
                      const std::string& base, const std::string& instance);

    /** Validate an approved READY plan before changing its state. Caller holds the plan lock. */
    int validate_checked(const std::string& expected_sha256, std::string& error) const;
    int start_checked(const std::string& expected_sha256, std::string& error);

    /**
     *  Rebuilds the object from an xml formatted string
     *    @param xml_str The xml-formatted string
     *
     *    @return 0 on success, -1 otherwise
     */
    int from_xml(const std::string& xml);

    int cid() const
    {
        return _cid;
    }

    PlanState state() const
    {
        return _state;
    }

    void state(PlanState state)
    {
        _state = state;
    }

    bool checked_execution() const { return _checked_execution; }

    void clear()
    {
        _checked_execution = false;
        _state = PlanState::NONE;
        _actions.clear();
        _request = {};
        _response_nonce.clear();
        _response_error.clear();
        _explicit_move_nonce.clear();
        _explicit_move_live = false;
        _admission_proof = {};
    }

    /**
     * Check if plan is completed and set appropriate state:
     * DONE or ERROR once every native action is resolved. A TIMEOUT action
     * still owns its native work and prevents completion.
     */
    void check_completed();

    // -------------------------------------------------------------------------
    // Plan Actions
    // -------------------------------------------------------------------------

    const std::vector<PlanAction>& actions() const
    {
        return _actions;
    }

    // Also recognize outstanding actions in historical plans whose old
    // scheduler published a terminal ERROR/TIMEOUT plan prematurely.
    bool execution_pending() const
    {
        if (_state == PlanState::APPLYING) return true;
        for (const auto& a : _actions)
            if (a.state() == PlanState::APPLYING || a.state() == PlanState::TIMEOUT)
                return true;
        return false;
    }

    PlanAction* get_next_action();

    /**
     * Mark action as finished, return false if the action is not in the plan
     */
    bool action_finished(int id, PlanState state);

    /**
     * Set the state of actions to TIMEOUT if they exceed the specified timeout.
     *
     * @param timeout The timeout value in seconds.
     */
    void timeout_actions(int timeout);


private:
    friend class PlanPool;

    /**
     * ID of the Plan, same as the associated Cluster ID. -1 is for placement
     * plans
     */
    int _cid = -1;

    /**
     *  Plan state
     */
    PlanState _state = PlanState::NONE;

    // Raw last acknowledged SQL body, not the reconstructed/edited plan.
    // It survives from_xml of an incoming scheduler response.
    std::string _persisted_body;
    std::string _generation;
    std::string _template_sha256;
    bool _checked_execution = false;
    OneDRSPlanRequest _request;
    one_drs_admission::Proof _admission_proof;
    // Driver response bindings are never written into durable plan identity.
    std::string _response_nonce, _response_error;
    std::string _explicit_move_nonce;
    bool _explicit_move_live = false;

    /**
     * List of actions which should be exectuted
    */
    std::vector<PlanAction> _actions;

    /**
     * The mutex for the PoolObject. This implementation assumes that the mutex
     * IS LOCKED when the class destructor is called.
     */
    std::mutex * _mutex = nullptr;

    /**
     * Attribute for check if is a read only object
     */
    bool  ro = false;

    /**
     *  Rebuilds the internal attributes using xpath
     */
    int rebuild_attributes();

    // -------------------------------------------------------------------------
    // Database Interface
    // -------------------------------------------------------------------------

    /**
     *  Bootstraps the database table(s) associated to the Cluster
     *    @return 0 on success
     */
    static int bootstrap(SqlDB * db);


    /**
     *  Callback function to unmarshall a Plan object
     *    @param num the number of columns read from the DB
     *    @para names the column names
     *    @para vaues the column values
     *    @return 0 on success
     */
    int select_cb(void *nil, int num, char **values, char **names);

    /**
     *  Reads the Plan (identified with its _cid) from the database.
     *    @param db pointer to the db
     *    @return 0 on success
     */
    int select(SqlDB * db) override;

    /**
     *  Writes the Plan in the database.
     *    @param db pointer to the db
     *    @return 0 on success
     */
    int insert(SqlDB * db, std::string& error_str) override
    {
        return insert_replace(db, false);
    }

    /**
     *  Updates the Plan in the database.
     *    @param db pointer to the db
     *    @return 0 on success
     */
    int update(SqlDB * db) override
    {
        return insert_replace(db, true);
    }

    int insert_replace(SqlDB *db, bool replace);

    /**
     *  Removes the Plan from the database.
     *    @param db pointer to the db
     *    @return 0 on success
     */
    int drop(SqlDB * db) override;
};

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

#endif /*PLAN_H_*/

