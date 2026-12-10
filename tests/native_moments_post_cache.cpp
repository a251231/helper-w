// Production ownership/cache code with synthetic native shared-control blocks.
// No WeChat process, network request, post content or real account is involved.
#include "../native/text_bridge.cpp"
#include <cassert>
#include <thread>

using Callback = void (__fastcall*)(void*);
struct Control {
    Callback* table;
    volatile LONG strong = 1, weak = 1;
    LONG destroyed = 0, deleted = 0;
};
static void __fastcall destroy(void* p) { ++static_cast<Control*>(p)->destroyed; }
static void __fastcall remove(void* p) { ++static_cast<Control*>(p)->deleted; }
static void __fastcall fail_destroy(void*) { RaiseException(0xe0421234, 0, 0, nullptr); }
static Callback table[]{destroy, remove}, failing_table[]{fail_destroy, remove};
static constexpr char account[128] = "wxid_offline_cache_owner";

static void test_bounded_owned_posts_survive_original_read_and_cache_replacement() {
    uint64_t app_value = 1, service_value = 2;
    Control app_control{table}, service_control{table};
    SharedMessage app{&app_value, &app_control}, service{&service_value, &service_control};
    std::array<uint64_t, 60> ids{};
    std::array<Control, 60> controls{};
    std::array<SharedMessage, 60> source{};
    for (size_t i = 0; i < source.size(); ++i) {
        ids[i] = 1000+i; controls[i].table = table;
        source[i] = {&ids[i], &controls[i]};
    }
    assert(moments_posts::publish(account, app, service, source.data(), source.size()) == 0);
    for (size_t i = 0; i < source.size(); ++i) assert(controls[i].strong == (i < 50 ? 2 : 1));
    auto in_comment = moments_posts::acquire(account, ids[0]);
    assert(in_comment && in_comment->count == 50);
    assert(!moments_posts::acquire("wxid_offline_different", ids[0]));
    assert(!moments_posts::acquire(account, ids[59]));
    // The successful read's complete vector and context can now be released.
    release_shared(app); release_shared(service);
    for (auto& pair : source) release_shared(pair);
    for (size_t i = 0; i < 50; ++i) assert(controls[i].strong == 1 && controls[i].destroyed == 0);
    uint64_t next_id = 2000;
    Control next_control{table};
    SharedMessage next_post{&next_id, &next_control};
    assert(moments_posts::publish(account, in_comment->app, in_comment->service, &next_post, 1) == 0);
    assert(!moments_posts::acquire(account, ids[0]));
    // A replacement/read/clear cannot destroy a post borrowed by an active comment.
    assert(moments_posts::clear() == 0);
    assert(controls[0].strong == 1 && in_comment->find(ids[0]));
    in_comment.reset();
    for (size_t i = 0; i < 60; ++i) assert(controls[i].destroyed == 1 && controls[i].deleted == 1);
    assert(app_control.destroyed == 1 && service_control.destroyed == 1);
    release_shared(next_post);
    assert(next_control.destroyed == 1 && next_control.deleted == 1);
    assert(live_tasks == 0); // Idle retained posts never block unrelated native sends.
}

static void test_expiry_and_failed_retain() {
    uint64_t id = 3000, context = 1;
    Control app_control{table}, service_control{table}, post_control{table};
    SharedMessage app{&context, &app_control}, service{&context, &service_control}, post{&id, &post_control};
    assert(moments_posts::publish(account, app, service, &post, 1) == 0);
    auto owned = moments_posts::acquire(account, id);
    owned->expires = 0;
    assert(!moments_posts::acquire(account, id));
    assert(post_control.strong == 2); // The active comment still owns this expired snapshot.
    owned.reset();
    assert(post_control.strong == 1);
    post_control.strong = 0;
    assert(moments_posts::publish(account, app, service, &post, 1) == ERROR_INVALID_DATA);
    assert(post_control.strong == 0); // A zero count must never be resurrected.
    assert(app_control.strong == 1 && service_control.strong == 1);
    release_shared(app); release_shared(service);
}

static void test_concurrent_expiry_and_acquisition() {
    uint64_t id = 4000, context = 1;
    Control app_control{table}, service_control{table}, post_control{table};
    SharedMessage app{&context, &app_control}, service{&context, &service_control}, post{&id, &post_control};
    std::thread reader([&] {
        for (int i = 0; i < 1000; ++i) {
            auto held = moments_posts::acquire(account, id);
            if (held) assert(held->find(id) && post_control.strong > 1);
        }
    });
    for (int i = 0; i < 100; ++i) {
        assert(moments_posts::publish(account, app, service, &post, 1) == 0);
        assert(moments_posts::clear() == 0);
    }
    reader.join();
    assert(moments_posts::clear() == 0);
    assert(app_control.strong == 1 && service_control.strong == 1 && post_control.strong == 1);
    release_shared(post); release_shared(service); release_shared(app);
}

static void test_uncertain_release_quarantines_without_a_second_decrement() {
    uint64_t id = 5000, context = 1;
    Control app_control{table}, service_control{table}, post_control{failing_table};
    SharedMessage app{&context, &app_control}, service{&context, &service_control}, post{&id, &post_control};
    assert(moments_posts::publish(account, app, service, &post, 1) == 0);
    release_shared(post); release_shared(service); release_shared(app);
    assert(moments_posts::clear() == ERROR_BUSY);
    assert(live_tasks == 1 && post_control.strong == 0);
    assert(app_control.strong == 1 && service_control.strong == 1);
    assert(moments_posts::clear() == ERROR_BUSY && post_control.strong == 0);
    assert(!moments_posts::acquire(account, id));
}

static void test_reply_comment_lookup_and_retain() {
    alignas(8) unsigned char post_buf[0x100]{};
    alignas(8) unsigned char comment_a[0x90]{};
    alignas(8) unsigned char comment_b[0x90]{};
    *reinterpret_cast<uint64_t*>(post_buf) = 7777;
    // Comment A uses 32-bit svr_comment_id at +0x00 with non-zero +0x04 aux dword (like WeChat 4.2.0.12)
    *reinterpret_cast<uint32_t*>(comment_a + 0x00) = 137;
    *reinterpret_cast<uint32_t*>(comment_a + 0x04) = 134;
    // Comment B uses 64-bit CommentId2 at +0x08
    *reinterpret_cast<uint64_t*>(comment_b + 0x08) = 9002;
    Control post_ctl{table}, ctl_a{table}, ctl_b{table};
    SharedMessage entries[2]{{comment_a, &ctl_a}, {comment_b, &ctl_b}};
    auto* vec = reinterpret_cast<sns_interaction_call::Vector*>(post_buf + 0x70);
    vec->begin = entries;
    vec->end = entries + 2;
    vec->capacity = entries + 2;
    SharedMessage post{post_buf, &post_ctl};

    const SharedMessage* hit_a = sns_interaction_call::find_reply_comment(&post, 137);
    assert(hit_a && hit_a->object == comment_a && hit_a->control == &ctl_a);
    const SharedMessage* hit = sns_interaction_call::find_reply_comment(&post, 9002);
    assert(hit && hit->object == comment_b && hit->control == &ctl_b);
    assert(!sns_interaction_call::find_reply_comment(&post, 9999));
    assert(!sns_interaction_call::find_reply_comment(&post, 0));

    SharedMessage retained{};
    assert(sns_interaction_call::retain_owned(&retained, hit));
    assert(ctl_b.strong == 2 && retained.object == comment_b);
    release_shared(retained);
    assert(ctl_b.strong == 1 && ctl_b.destroyed == 0);

    // Config validation: reply_comment_id allowed for action=2, rejected for action=1
    wxbot_sns_interaction::Config cfg{};
    cfg.base.size = sizeof(cfg);
    cfg.base.pid = GetCurrentProcessId();
    std::memcpy(cfg.account, account, sizeof(account));
    cfg.sns_id = 7777;
    cfg.timeout_ms = 5000;
    cfg.action = 2;
    std::memcpy(cfg.content, "hi", 3);
    cfg.operation_id = 123;
    cfg.reply_comment_id = 9002;
    assert(wxbot_sns_interaction::validate(&cfg));
    cfg.action = 1;
    cfg.content[0] = '\0';
    assert(!wxbot_sns_interaction::validate(&cfg));
    cfg.reply_comment_id = 0;
    assert(wxbot_sns_interaction::validate(&cfg));

    // Profile 4 (4.2.0.12) SNS address map covers Like, Comment, and Validate.
    const LONG saved_profile = InterlockedExchange(&core_profile_id, 4);
    assert(core_sns_address(0x10000000ULL, 0x30640f0) == 0x10000000ULL + 0x31289a0);
    assert(core_sns_address(0x10000000ULL, 0x3065ac0) == 0x10000000ULL + 0x312a370);
    assert(core_sns_address(0x10000000ULL, 0x43b1800) == 0x10000000ULL + 0x44731b0);
    assert(core_sns_address(0x10000000ULL, 0x5737070) == 0);
    InterlockedExchange(&core_profile_id, saved_profile);
}

int main() {
    test_bounded_owned_posts_survive_original_read_and_cache_replacement();
    test_expiry_and_failed_retain();
    test_concurrent_expiry_and_acquisition();
    assert(moments_posts::queries == 0); // Ownership/lookup has no homepage-request path.
    test_reply_comment_lookup_and_retain();
    test_uncertain_release_quarantines_without_a_second_decrement();
    std::puts("Moments post cache ownership & reply comment: passed");
}
