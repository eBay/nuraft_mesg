/*********************************************************************************
 * Modifications Copyright 2017-2019 eBay Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *    https://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software distributed
 * under the License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
 * CONDITIONS OF ANY KIND, either express or implied. See the License for the
 * specific language governing permissions and limitations under the License.
 *
 *********************************************************************************/
#pragma once

#include <memory>
#include <string>

#include <boost/uuid/uuid_io.hpp>
#include <boost/uuid/random_generator.hpp>
#include <boost/uuid/string_generator.hpp>
#include <sisl/grpc/rpc_client.hpp>
#include <sisl/logging/logging.h>
#include <sisl/options/options.h>
#include <nlohmann/json.hpp>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <stdexec/execution.hpp>

// Drive a coroutine control-plane / data task (sisl::async::task) to completion synchronously and return
// its result. The manager/factory/data-service APIs are now coroutine-native (null_async_task / async_task);
// tests consume them on the calling thread via stdexec::sync_wait.
template < typename TaskT >
static auto sync_get(TaskT&& task) {
    return std::get< 0 >(stdexec::sync_wait(std::forward< TaskT >(task)).value());
}

// Group state settles at the pace of the host, so tests wait on the state they assert rather than for a fixed time.
// The deadline bounds a real failure; the result names the condition that never held.
template < typename Pred >
static ::testing::AssertionResult eventually(std::string const& what, Pred&& cond,
                                             std::chrono::milliseconds poll = std::chrono::milliseconds(10),
                                             std::chrono::milliseconds timeout = std::chrono::seconds(30)) {
    auto const deadline = std::chrono::steady_clock::now() + timeout;
    while (!cond()) {
        if (std::chrono::steady_clock::now() > deadline) {
            return ::testing::AssertionFailure() << "timed out after " << timeout.count() << "ms waiting for: " << what;
        }
        std::this_thread::sleep_for(poll);
    }
    return ::testing::AssertionSuccess();
}

// A leader rejects membership changes until its own configuration has committed, so retry the change until it is
// accepted.
template < typename MakeTask >
static ::testing::AssertionResult eventually_ok(std::string const& what, MakeTask&& make_task) {
    return eventually(what, [&] { return static_cast< bool >(sync_get(make_task())); }, std::chrono::milliseconds(100));
}

#include "libnuraft/cluster_config.hxx"
#include "libnuraft/state_machine.hxx"
#include "nuraft_mesg/nuraft_mesg.hpp"
#include "lib/mesg_factory.hpp"
#include "lib/manager_impl.hpp"

#include "test_state_manager.h"

SISL_LOGGING_INIT(NURAFTMESG_LOG_MODS)

SISL_OPTIONS_ENABLE(logging)

constexpr auto rpc_backoff = 50;
constexpr auto heartbeat_period = 100;
constexpr auto elect_to_low = heartbeat_period * 2;
constexpr auto elect_to_high = elect_to_low * 2;

namespace nuraft_mesg {

class TestApplication : public messaging_application, public std::enable_shared_from_this< TestApplication > {
public:
    std::string name_;
    uint32_t port_;
    boost::uuids::uuid id_;
    std::shared_ptr< manager > instance_;
    std::shared_ptr< ManagerImpl > impl_inst_; // test-only: access to internal methods not on manager
    bool data_svc_;

    std::map< group_id_t, std::shared_ptr< test_state_mgr > > state_mgr_map_;

    TestApplication(std::string const& name, uint32_t port) : name_(name), port_(port) {
        id_ = boost::uuids::random_generator()();
    }
    ~TestApplication() override = default;

    void set_id(boost::uuids::uuid const& id) { id_ = id; }

    std::string lookup_peer(peer_id_t const& peer) override {
        auto lg = std::scoped_lock(lookup_lock_);
        return (lookup_map_.count(peer) > 0) ? lookup_map_[peer] : std::string();
    }

    std::shared_ptr< mesg_state_mgr > create_state_mgr(int32_t const srv_id, group_id_t const& group_id) override {
        auto [it, happened] =
            state_mgr_map_.try_emplace(group_id, std::make_shared< test_state_mgr >(srv_id, id_, group_id));
        RELEASE_ASSERT(happened, "Failed!");
        if (data_svc_) it->second->register_data_service_apis(instance_.get());
        return std::static_pointer_cast< mesg_state_mgr >(it->second);
    }

    void map_peers(std::map< nuraft_mesg::peer_id_t, std::string > const& peers) {
        auto lg = std::scoped_lock(lookup_lock_);
        lookup_map_ = peers;
    }

    void start(bool data_svc_enabled = false) {
        data_svc_ = data_svc_enabled;
        auto params = manager::params();
        params.server_uuid_ = id_;
        params.mesg_port_ = port_;
        params.default_group_type_ = "test_type";
        params.max_send_message_size_ = 65 * 1024 * 1024;
        params.max_receive_message_size_ = 65 * 1024 * 1024;
        impl_inst_ = std::make_shared< ManagerImpl >(params, weak_from_this());
        impl_inst_->start(data_svc_enabled);
        instance_ = std::make_shared< manager >(impl_inst_);
        auto r_params = nuraft::raft_params()
                            .with_election_timeout_lower(elect_to_low)
                            .with_election_timeout_upper(elect_to_high)
                            .with_hb_interval(heartbeat_period)
                            .with_max_append_size(10)
                            .with_rpc_failure_backoff(rpc_backoff)
                            .with_auto_forwarding(false)
                            .with_snapshot_enabled(0);
        r_params.return_method_ = nuraft::raft_params::async_handler;
        instance_->register_mgr_type("test_type", r_params);
    }

private:
    std::mutex lookup_lock_;
    std::map< nuraft_mesg::peer_id_t, std::string > lookup_map_;
};

struct custom_factory : public nuraft_mesg::group_factory {
    custom_factory(int const raft_threads, int const data_threads, nuraft_mesg::group_id_t const& name) :
            nuraft_mesg::group_factory::group_factory(raft_threads, data_threads, name, nullptr) {}

    // This fixture treats the cached messaging_client as healthy unless the
    // test explicitly forces a reconnect. This avoids coupling cache-sharing
    // tests to the asynchronous gRPC channel readiness state.
    nuraft::cmd_result_code reinit_client(nuraft_mesg::peer_id_t const& client,
                                          std::shared_ptr< nuraft::rpc_client >& raft_client) override {
        if (force_recreate_) {
            return group_factory::create_client(client, raft_client);
        }
        return nuraft::OK;
    }

    void force_recreate(bool value) { force_recreate_ = value; }

    std::shared_ptr< nuraft::rpc_client > cached_transport(nuraft_mesg::peer_id_t const& peer) {
        std::shared_lock< client_factory_lock_type > lock(_client_lock);
        auto const it = _clients.find(peer);
        return it == _clients.end() ? nullptr : it->second;
    }

    std::string lookup_endpoint(nuraft_mesg::peer_id_t const& peer) override {
        auto lg = std::scoped_lock(lookup_lock_);
        return (lookup_map_.count(peer) > 0) ? lookup_map_[peer] : std::string();
    }

    void map_peers(std::map< nuraft_mesg::peer_id_t, std::string > const& peers) {
        auto lg = std::scoped_lock(lookup_lock_);
        lookup_map_ = peers;
    }
    std::mutex lookup_lock_;
    std::map< nuraft_mesg::peer_id_t, std::string > lookup_map_;
    bool force_recreate_{false};
};

extern nuraft::ptr< nuraft::cluster_config > fromClusterConfig(nlohmann::json const& cluster_config);

} // namespace nuraft_mesg

using namespace nuraft_mesg;
using testing::_;
using testing::Return;

class MessagingFixtureBase : public ::testing::Test {
protected:
    std::shared_ptr< TestApplication > app_1_;
    std::shared_ptr< TestApplication > app_2_;
    std::shared_ptr< TestApplication > app_3_;

    std::vector< uint32_t > ports;
    std::map< nuraft_mesg::peer_id_t, std::string > lookup_map;

    group_id_t group_id_;

    std::shared_ptr< custom_factory > custom_factory_;

    void get_random_ports(const uint16_t n) {
        auto cur_size = ports.size();
        for (; ports.size() < cur_size + n;) {
            uint32_t r = test_state_mgr::get_random_num();
            if (std::find(ports.begin(), ports.end(), r) == ports.end()) {
                ports.emplace_back(r);
            }
        }
    }

    void SetUp() override {
        // generate 3 random port numbers
        get_random_ports(3u);

        app_1_ = std::make_shared< TestApplication >("sm1", ports[0]);
        app_2_ = std::make_shared< TestApplication >("sm2", ports[1]);
        app_3_ = std::make_shared< TestApplication >("sm3", ports[2]);

        lookup_map.emplace(app_1_->id_, fmt::format("127.0.0.1:{}", ports[0]));
        lookup_map.emplace(app_2_->id_, fmt::format("127.0.0.1:{}", ports[1]));
        lookup_map.emplace(app_3_->id_, fmt::format("127.0.0.1:{}", ports[2]));

        app_1_->map_peers(lookup_map);
        app_2_->map_peers(lookup_map);
        app_3_->map_peers(lookup_map);
    }

    void TearDown() override {
        if (app_3_) {
            app_3_->instance_->leave_group(group_id_);
        }
        app_2_->instance_->leave_group(group_id_);
        app_1_->instance_->leave_group(group_id_);
    }

    void start(bool data_svc_enabled = false) {
        app_1_->start(data_svc_enabled);
        app_2_->start(data_svc_enabled);
        app_3_->start(data_svc_enabled);

        group_id_ = boost::uuids::random_generator()();

        EXPECT_TRUE(sync_get(app_1_->instance_->create_group(group_id_, "test_type")));
        ASSERT_TRUE(eventually("app_1 leads the new group", [this] { return is_leader(app_1_); }));

        // Use app1 to add Server 2
        ASSERT_TRUE(eventually_ok("app_1 adds app_2", [this] {
            return app_1_->instance_->add_member(group_id_,
                                                 nuraft::srv_config(to_server_id(app_2_->id_), to_string(app_2_->id_)));
        }));

        custom_factory_ = std::make_shared< custom_factory >(2, 2, group_id_);
        custom_factory_->map_peers(lookup_map);

        // Use custom factory to add Server 3
        auto factory = std::make_shared< mesg_factory >(custom_factory_, group_id_, "test_type");
        auto const dest_cfg = nuraft::srv_config(to_server_id(app_1_->id_), to_string(app_1_->id_));
        ASSERT_TRUE(eventually_ok(
            "app_1 adds app_3", [&] { return factory->add_server(to_server_id(app_3_->id_), app_3_->id_, dest_cfg); }));
        ASSERT_TRUE(eventually("app_1's config lists 3 members", [this] { return config_size(app_1_) == 3; }));
    }

    bool is_leader(std::shared_ptr< TestApplication > const& app) {
        auto it = app->state_mgr_map_.find(group_id_);
        if (it == app->state_mgr_map_.end()) return false;
        auto ctx = it->second->get_repl_context();
        return ctx && ctx->is_raft_leader();
    }

    size_t config_size(std::shared_ptr< TestApplication > const& app) {
        std::vector< std::shared_ptr< nuraft::srv_config > > srv_list;
        app->impl_inst_->get_srv_config_all(group_id_, srv_list);
        return srv_list.size();
    }
};

int main(int argc, char* argv[]) {
    int parsed_argc = argc;
    ::testing::InitGoogleTest(&parsed_argc, argv);
    SISL_OPTIONS_LOAD(parsed_argc, argv, logging);
    sisl::logging::SetLogger(std::string(argv[0]));
    spdlog::set_pattern("[%D %T.%e] [%n] [%^%l%$] [%t] %v");
    return RUN_ALL_TESTS();
    // sisl::GrpcAsyncClientWorker::shutdown_all();
}
