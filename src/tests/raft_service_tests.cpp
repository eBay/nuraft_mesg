#include "test_fixture.ipp"

#include <boost/scope_exit.hpp>
#include <libnuraft/raft_server.hxx>

static nuraft::ptr< nuraft::buffer > create_message(nlohmann::json const& j_obj) {
    auto v_msgpack = nlohmann::json::to_msgpack(j_obj);
    auto buf = nuraft::buffer::alloc(v_msgpack.size() + sizeof(int32_t));
    buf->put(&v_msgpack[0], v_msgpack.size());
    buf->pos(0);
    return buf;
}

class MessagingFixture : public MessagingFixtureBase {
protected:
    void SetUp() override {
        MessagingFixtureBase::SetUp();
        start(true);
    }
};

TEST_F(MessagingFixture, ReportsPeerApplyWithoutWaiting) {
    using namespace std::chrono_literals;

    auto* const leader_ctx = app_1_->state_mgr_map_.at(group_id_)->get_repl_context();
    auto* const follower_ctx = app_3_->state_mgr_map_.at(group_id_)->get_repl_context();
    ASSERT_TRUE(leader_ctx && leader_ctx->is_raft_leader());
    ASSERT_TRUE(follower_ctx && !follower_ctx->is_raft_leader());
    auto& leader = *leader_ctx->raft_server();
    auto& follower = *follower_ctx->raft_server();

    auto const follower_id = to_string(app_3_->id_);
    auto const wait_for_follower = [&](auto const& predicate) {
        return eventually("leader observes follower apply progress", [&] {
            for (auto const& peer : leader_ctx->get_raft_status()) {
                if (peer.id_ == follower_id && predicate(peer)) {
                    return true;
                }
            }
            return false;
        });
    };
    ASSERT_TRUE(wait_for_follower(
        [](peer_info const& peer) { return peer.last_log_idx_ > 0 && peer.last_sm_committed_idx_ == 0; }));
    ASSERT_TRUE(eventually("follower lists itself", [&] { return follower_ctx->get_raft_status().size() == 1; }));

    auto params = leader.get_current_params();
    ASSERT_FALSE(params.track_peers_sm_commit_idx_);
    params.report_peers_sm_commit_idx_ = true;
    leader.update_params(params);
    ASSERT_TRUE(wait_for_follower([](peer_info const& peer) { return peer.last_sm_committed_idx_ > 0; }))
        << "Leader must know the follower's applied index before pausing it";

    follower.pause_state_machine_execution(0);
    BOOST_SCOPE_EXIT_ALL(&follower) { follower.resume_state_machine_execution(); };
    ASSERT_TRUE(follower.wait_for_state_machine_pause(1000));
    auto const paused_idx = follower.get_committed_log_idx();
    ASSERT_GT(paused_idx, 0u);

    auto const appended_idx = leader.get_last_log_idx() + 1;
    auto append = leader.append_entries({create_message({{"op_type", 2}})});
    ASSERT_TRUE(append);
    ASSERT_TRUE(eventually(
        "write completes with a paused follower", [&] { return append->has_result(); }, 20ms, 5s))
        << "Write completion must not wait for the paused follower";
    ASSERT_EQ(append->get_result_code(), nuraft::OK);

    ASSERT_TRUE(wait_for_follower([&](peer_info const& peer) {
        return peer.last_log_idx_ >= appended_idx && peer.last_sm_committed_idx_ == paused_idx;
    })) << "Leader should see the follower's applied index lag its appended index";

    auto const local_status = follower_ctx->get_raft_status();
    ASSERT_EQ(local_status.size(), 1u);
    EXPECT_EQ(local_status.front().last_sm_committed_idx_, paused_idx);
    ASSERT_TRUE(eventually("leader reports its local applied index", [&] {
        for (auto const& peer : leader_ctx->get_raft_status()) {
            if (peer.id_ == to_string(app_1_->id_) && peer.last_sm_committed_idx_ >= appended_idx) {
                return true;
            }
        }
        return false;
    }));

    follower.resume_state_machine_execution();
    EXPECT_TRUE(wait_for_follower([&](peer_info const& peer) { return peer.last_sm_committed_idx_ >= appended_idx; }))
        << "A heartbeat should report catch-up without another write";
}

// Every MessagingFixture setups a whole new default RAFT group, we put all the tests here
// that operate on this group so we don't have to restart it over and over.
TEST_F(MessagingFixture, BasicTests) {
    auto const bogus_uuid = boost::uuids::random_generator()();
    auto buf = create_message(nlohmann::json{
        {"op_type", 2},
    });

    auto sm1 = app_1_->state_mgr_map_[group_id_];
    auto sm2 = app_2_->state_mgr_map_[group_id_];
    ASSERT_TRUE(sm1 && sm2);
    auto repl_ctx1 = sm1->get_repl_context();
    auto repl_ctx2 = sm2->get_repl_context();
    ASSERT_TRUE(repl_ctx1 && repl_ctx2);
    // app_1 is leader
    EXPECT_TRUE(repl_ctx1->is_raft_leader());

    // Basic resiliency test (append_entries)
    EXPECT_TRUE(sync_get(app_1_->impl_inst_->append_entries(group_id_, {buf})));

    // Simulate a Member crash
    auto our_id = app_3_->id_;
    app_3_.reset();

    // Commit message
    buf = create_message(nlohmann::json{
        {"op_type", 2},
    });
    auto factory = std::make_shared< mesg_factory >(custom_factory_, group_id_, "test_type");
    auto const dest_cfg_1 = nuraft::srv_config(to_server_id(app_1_->id_), to_string(app_1_->id_));
    auto const dest_cfg_2 = nuraft::srv_config(to_server_id(app_2_->id_), to_string(app_2_->id_));
    EXPECT_TRUE(sync_get(factory->append_entry(buf, dest_cfg_1)));
    EXPECT_TRUE(sync_get(factory->append_entry(buf, dest_cfg_2)));

    app_3_ = std::make_shared< TestApplication >("sm3", ports[2]);
    app_3_->set_id(our_id);
    app_3_->map_peers(lookup_map);
    app_3_->start(true);
    auto sm3 = std::make_shared< test_state_mgr >(nuraft_mesg::to_server_id(our_id), our_id, group_id_);
    ASSERT_TRUE(app_3_->instance_->join_group(group_id_, "test_type", sm3));
    auto app_3_leads = [&sm3] {
        auto ctx = sm3->get_repl_context();
        return ctx && ctx->is_raft_leader();
    };
    auto app_3_follows_leader = [&] {
        auto ctx = sm3->get_repl_context();
        return ctx &&
            ((ctx->raft_leader_id() == to_string(app_1_->id_) && repl_ctx1->is_raft_leader()) ||
             (ctx->raft_leader_id() == to_string(app_2_->id_) && repl_ctx2->is_raft_leader()));
    };
    ASSERT_TRUE(eventually("rejoined app_3 follows the leader", app_3_follows_leader));
    EXPECT_FALSE(sync_get(app_3_->instance_->become_leader(bogus_uuid)));
    EXPECT_TRUE(sync_get(app_3_->instance_->become_leader(group_id_)));
    // now app_3 is the leader via explicity reqeust
    ASSERT_TRUE(eventually("app_3 leads after become_leader", app_3_leads));
    EXPECT_TRUE(sync_get(app_3_->impl_inst_->append_entries(group_id_, {buf})));

    // Test sending a message for a group the messaging service is not aware of.
    EXPECT_FALSE(sync_get(app_1_->instance_->add_member(bogus_uuid, bogus_uuid)));

    // Simulate app_3 crash again
    app_3_.reset();

    // Either survivor can win, depending on how much of the old leader's log it replicated.
    ASSERT_TRUE(eventually("survivors elect a leader after app_3 crashes",
                           [&] { return repl_ctx1->is_raft_leader() || repl_ctx2->is_raft_leader(); }));

    // restart app_3
    app_3_ = std::make_shared< TestApplication >("sm3", ports[2]);
    app_3_->set_id(our_id);
    app_3_->map_peers(lookup_map);
    app_3_->start(true);
    sm3 = std::make_shared< test_state_mgr >(nuraft_mesg::to_server_id(our_id), our_id, group_id_);
    ASSERT_TRUE(app_3_->instance_->join_group(group_id_, "test_type", sm3));
    ASSERT_TRUE(eventually("restarted app_3 follows the leader", app_3_follows_leader));

    // app_3 take over leadership
    EXPECT_TRUE(sync_get(app_3_->instance_->become_leader(group_id_)));
    // now app_3 is the leader via explicity reqeust
    ASSERT_TRUE(eventually("app_3 leads after become_leader", app_3_leads));

    // Add a 4th Member to the Group
    std::vector< std::shared_ptr< nuraft::srv_config > > srv_list;
    app_3_->impl_inst_->get_srv_config_all(group_id_, srv_list);
    EXPECT_EQ(srv_list.size(), 3u);

    // Ensure lookup_works for the new member
    get_random_ports(1u);
    auto app_4 = std::make_shared< TestApplication >("sm4", ports[3]);
    lookup_map.emplace(app_4->id_, fmt::format("127.0.0.1:{}", ports[3]));
    app_1_->map_peers(lookup_map);
    app_2_->map_peers(lookup_map);
    app_3_->map_peers(lookup_map);
    app_4->map_peers(lookup_map);
    app_4->start();

    // Add the member and wait
    EXPECT_TRUE(
        eventually_ok("app_3 adds app_4", [&] { return app_3_->instance_->add_member(group_id_, app_4->id_); }));

    // New member should appear in config now
    EXPECT_TRUE(eventually("app_3's config lists 4 members", [&] { return config_size(app_3_) == 4; }));

    // Remove a member now
    EXPECT_TRUE(
        eventually_ok("app_3 removes app_1", [&] { return app_3_->instance_->rem_member(group_id_, app_1_->id_); }));

    // Unknown Group Tests
    app_1_->instance_->leave_group(bogus_uuid);

    EXPECT_FALSE(sync_get(app_1_->impl_inst_->append_entries(bogus_uuid, {buf})));

    // Expect failure trying to remove unknown member
    auto const dest_cfg = nuraft::srv_config(to_server_id(app_1_->id_), to_string(app_1_->id_));
    EXPECT_FALSE(sync_get(factory->rem_server(1000, dest_cfg)));

    // Expect failure trying to remove unknown group
    EXPECT_FALSE(sync_get(app_2_->instance_->rem_member(bogus_uuid, app_3_->id_)));

    // Needed since app_4 is not part of TearDown
    app_4->instance_->leave_group(group_id_);
}

// NuRaft peer::recreate_rpc() calls factory->create_client() again and relies on
// rpc_client::get_id() changing so delayed responses are treated as stale and
// skip bytes_in_flight_sub(). mesg_factory must mint a new outer wrapper on
// reinit even when the underlying messaging_client is reused.
TEST_F(MessagingFixture, RecreateClientChangesRpcId) {
    auto factory = std::make_shared< mesg_factory >(custom_factory_, group_id_, "test_type");

    auto first = factory->create_client(to_string(app_2_->id_));
    ASSERT_NE(first, nullptr);
    auto const first_id = first->get_id();

    auto second = factory->create_client(to_string(app_2_->id_));
    ASSERT_NE(second, nullptr);

    EXPECT_NE(first.get(), second.get()) << "recreate must return a new rpc_client object";
    EXPECT_NE(first_id, second->get_id()) << "recreate must change rpc_client::get_id() for NuRaft stale check";
}

TEST_F(MessagingFixture, DataPathReinitPreservesRpcClientId) {
    auto factory = std::make_shared< mesg_factory >(custom_factory_, group_id_, "test_type");
    auto const peer = app_2_->id_;

    auto first = factory->create_client(to_string(peer));
    ASSERT_NE(first, nullptr);
    auto const first_transport = custom_factory_->cached_transport(peer);
    ASSERT_NE(first_transport, nullptr);

    custom_factory_->force_recreate(true);
    auto refreshed = factory->create_or_reinit_client(peer);
    custom_factory_->force_recreate(false);

    ASSERT_NE(refreshed, nullptr);
    EXPECT_EQ(refreshed.get(), first.get()) << "data-path reinit must preserve the existing wrapper";
    EXPECT_EQ(refreshed->get_id(), first->get_id()) << "data-path reinit must preserve rpc_client identity";
    EXPECT_NE(custom_factory_->cached_transport(peer), first_transport)
        << "data-path reinit must still refresh the shared messaging_client";
}

// Two raft groups share one group_factory. Verify the shared messaging_client
// cache: initial creates share one transport; after group1 replaces it, group2
// must adopt that same refreshed transport on its next create/reinit.
TEST_F(MessagingFixture, SharedGroupFactoryReusesReinitTransport) {
    auto group1 = std::make_shared< mesg_factory >(custom_factory_, group_id_, "test_type");
    auto const group2_id = boost::uuids::random_generator()();
    auto group2 = std::make_shared< mesg_factory >(custom_factory_, group2_id, "test_type");
    auto const peer = app_2_->id_;

    ASSERT_NE(group1->create_client(to_string(peer)), nullptr);
    auto const group1_initial_transport = custom_factory_->cached_transport(peer);
    ASSERT_NE(group1_initial_transport, nullptr);

    ASSERT_NE(group2->create_or_reinit_client(peer), nullptr);
    auto const group2_initial_transport = custom_factory_->cached_transport(peer);
    EXPECT_EQ(group2_initial_transport, group1_initial_transport)
        << "both groups must initially share one messaging_client";

    // Replace the shared transport once (simulates dead connection / bad_service).
    custom_factory_->force_recreate(true);
    ASSERT_NE(group1->create_client(to_string(peer)), nullptr);
    custom_factory_->force_recreate(false);

    auto const group1_refreshed_transport = custom_factory_->cached_transport(peer);
    ASSERT_NE(group1_refreshed_transport, nullptr);
    EXPECT_NE(group1_refreshed_transport, group1_initial_transport)
        << "group1 reinit must publish a new messaging_client into the shared cache";
    EXPECT_EQ(group2_initial_transport, group1_initial_transport)
        << "group2 still observes the original transport until it reinits";

    ASSERT_NE(group2->create_or_reinit_client(peer), nullptr);
    EXPECT_EQ(custom_factory_->cached_transport(peer), group1_refreshed_transport)
        << "group2 reinit must reuse group1's refreshed messaging_client, not allocate another";
}

// Counterpart to SharedGroupFactoryReusesReinitTransport where the DATA PATH
// (not NuRaft recreate_rpc) is the trigger that replaces the shared transport.
// After group1's data-path reinit updates group_factory's cache, group2's next
// reinit must adopt that transport instead of allocating a separate connection.
TEST_F(MessagingFixture, SharedGroupFactoryDataPathUpdatesCache) {
    auto group1 = std::make_shared< mesg_factory >(custom_factory_, group_id_, "test_type");
    auto const group2_id = boost::uuids::random_generator()();
    auto group2 = std::make_shared< mesg_factory >(custom_factory_, group2_id, "test_type");
    auto const peer = app_2_->id_;

    // raft_held simulates NuRaft's peer._rpc after recreate_rpc().
    auto raft_held = group1->create_client(to_string(peer));
    ASSERT_NE(raft_held, nullptr);
    ASSERT_NE(group2->create_or_reinit_client(peer), nullptr);
    auto const initial_transport = custom_factory_->cached_transport(peer);
    ASSERT_NE(initial_transport, nullptr);

    // group1 data-path reinit replaces the shared transport in group_factory.
    custom_factory_->force_recreate(true);
    auto data_path_result = group1->create_or_reinit_client(peer);
    custom_factory_->force_recreate(false);

    ASSERT_NE(data_path_result, nullptr);
    // data-path reinit calls setClient() on the existing wrapper in place, so the
    // object NuRaft holds (raft_held) is the same object that now points to the
    // new transport - no extra send failure needed before NuRaft benefits.
    EXPECT_EQ(data_path_result.get(), raft_held.get())
        << "data-path reinit must update NuRaft's held wrapper in place, not replace it";

    auto const refreshed_transport = custom_factory_->cached_transport(peer);
    ASSERT_NE(refreshed_transport, nullptr);
    EXPECT_NE(refreshed_transport, initial_transport)
        << "data-path reinit must publish a new messaging_client into group_factory cache";

    // group2's next reinit must reuse refreshed_transport, not create a third connection.
    ASSERT_NE(group2->create_or_reinit_client(peer), nullptr);
    EXPECT_EQ(custom_factory_->cached_transport(peer), refreshed_transport)
        << "group2 reinit must adopt the transport already in group_factory, not allocate another";
}
