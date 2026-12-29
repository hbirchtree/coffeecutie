#pragma once

#include <peripherals/libc/types.h>
#include <peripherals/stl/error_code.h>
#include <peripherals/stl/standard_exceptions.h>
#include <peripherals/stl/types.h>
#include <peripherals/typing/vectors/vector_types.h>
#include <url/url.h>

#include <map>
#include <optional>
#include <set>
#include <vector>

#include <coffee/jni/jnipp.h>

#include <android_native_app_glue.h>

#include <jni.h>

struct android_app;
struct AAsset;
struct AAssetManager;
struct AInputQueue;
struct ALooper;
struct ANativeWindow;
struct ANativeActivity;
struct AConfiguration;

using app_cmd_t = decltype(APP_CMD_START);

namespace android {

using libc_types::f32;
using libc_types::i32;
using libc_types::u32;

struct jni_error_category : std::error_category
{
    virtual const char* name() const noexcept;
    virtual std::string message(int error_code) const;
};

using jni_error_code = stl_types::domain_error_code<jint, jni_error_category>;

struct ScopedJNI
{
    JNIEnv* jniEnvironment;
    JavaVM* javaVm;

    ScopedJNI(JavaVM* jvm)
        : javaVm(jvm)
    {
        jni_error_code ec;

        auto envcode =
            javaVm->GetEnv(C_RCAST<void**>(&jniEnvironment), JNI_VERSION_1_6);

        switch(envcode)
        {
        case JNI_EDETACHED:
            break;
        case JNI_OK:
            return;
        default: {
            ec = envcode;
            C_ERROR_CHECK(ec);
            return;
        }
        }

        auto code = javaVm->AttachCurrentThread(&jniEnvironment, nullptr);

        if(code != JNI_OK)
        {
            ec = code;
            C_ERROR_CHECK(ec);
        }
    }

    ~ScopedJNI()
    {
    }

    JNIEnv* env()
    {
        return jniEnvironment;
    }
};

struct intent
{
    intent();

    std::string action();

    std::string data();

    std::set<std::string> categories();

    std::map<std::string, std::string> extras();

    std::optional<std::string> extra(std::string const& key);

    int flags();

  private:
    jnipp::wrapping::jobject m_intent;
};

struct app_info
{
    std::string package_name();
    int         sdk_version();

    platform::url::Url                data_path();
    platform::url::Url                cache_path();
    platform::url::Url                external_data_path();
    std::optional<platform::url::Url> obb_path();
    std::vector<std::string>          abis();

    std::optional<jnipp::wrapping::jobject> get_service(
        std::string const& service, std::optional<std::string> service_type);

    std::optional<jnipp::wrapping::jobject> input_method_service();
    std::optional<jnipp::wrapping::jobject> input_service();

    ANativeActivity* activity() const;
    AConfiguration*  configuration() const;
    AInputQueue*     input_queue() const;
    ALooper*         looper() const;

    enum class device_type_t
    {
        unknown,

        phone,
        tv,
        vr_headset,
    };

    device_type_t            device_type() const;
    std::vector<std::string> system_features() const;
};

/*! Keeps input from the window while the game thread cannot read it: Android
 * offers to close an app that leaves an event unanswered for 5 seconds */
struct input_hold
{
    input_hold();
    ~input_hold();

    input_hold(input_hold const&)            = delete;
    input_hold& operator=(input_hold const&) = delete;
};

struct app_objects
{
    static jnipp::wrapping::jobject display();
    static jnipp::wrapping::jobject window();
    static jnipp::wrapping::jobject activity();
    static jnipp::wrapping::jobject decor_view();
};

struct input_method_manager
{
    static void show_soft_input();
    static void hide_soft_input();
};

/* Text from input methods, through an editor view of the activity's own
 * (dev.speen.CoffeeNativeActivity): NativeActivity's view has none, so soft
 * keyboards and their compositions never reach native code without it */
struct text_input
{
    struct event
    {
        bool        composing{false}; /* else written */
        std::string text;             /* UTF-8 */
    };

    /* False if the activity has no such editor */
    static bool                 start();
    static void                 stop();
    static std::optional<event> next();
};

/* A folder from user storage, through the system's picker. Documents the
 * picker grants come back as descriptors, linked by name into a private
 * folder: native code opens paths, and Android 11+ allows no other path in */
struct picked_directory
{
    static void                       pick();
    /* The folder picked, on this run or an earlier one */
    static std::optional<std::string> current();
    /* The folder once per pick, as a pick restarts the activity */
    static std::optional<std::string> poll();
};

struct key_character_map
{
    /* Unicode code point for the key, 0 if it produces none */
    static libc_types::i32 unicode_char(
        libc_types::i32 device, libc_types::i32 keycode, libc_types::i32 meta);
};

struct network_stats
{
    enum network_class
    {
        network_class_mobile = 0,
        network_class_wifi   = 1,
    };

    struct result_t
    {
        result_t(libc_types::u64 rx = 0, libc_types::u64 tx = 0)
            : rx(rx)
            , tx(tx)
        {
        }

        libc_types::u64 rx, tx;
    };

    std::optional<result_t> query(network_class net = network_class_mobile);
};

struct activity_manager
{
    struct memory_info
    {
        libc_types::u64 available{0}, threshold{0}, low_mem{0}, total{0};
    };

    struct config_info
    {
        struct
        {
            libc_types::i32 gles_version{0};
            libc_types::i32 input_features{0};
            libc_types::i32 keyboard_type{0};
            libc_types::i32 touchscreen{0};
        } req;
    };

    struct window_info
    {
        ANativeActivity* activity{nullptr};
        ANativeWindow*   window{nullptr};
        ::jobject        activity_object{};
    };

    std::optional<memory_info> get_mem_info();
    std::optional<config_info> get_config_info();

    std::optional<window_info> window();

    AAssetManager* asset_manager();

    bool clear_app_data();

    bool is_low_ram_device();
    bool is_test_harness();
    bool is_user_harness();
    bool is_monkey();
};

struct display_info
{
    enum hdr_mode_t
    {
        none         = 0x0,
        dolby_vision = 0x1,
        hdr10        = 0x2,
        hlg          = 0x4,
        hdr10_plus   = 0x8,
    };

    enum rotation_t
    {
        portrait_0,
        landscape_90,
        portrait_180,
        landscape_270,
    };

    struct insets_t
    {
        f32 top, bottom, left, right;
    };

    hdr_mode_t hdr_modes();
    bool       is_low_latency();
    bool       is_wide_gamut();

    std::optional<insets_t> safe_insets();
    rotation_t              rotation();

    typing::vector_types::Vecf2 size();
    typing::vector_types::Vecf2 physical_size();

    f32 dpi();
    f32 refresh_rate();
};

C_FLAGS(display_info::hdr_mode_t, u32);

/* An extended-range layer over the window from dev.speen.CoffeeNativeActivity,
 * for scRGB output NativeActivity's own surface clips to SDR white */
struct hdr_layer
{
    /* An ANativeWindow*, null where the activity or platform has none */
    static void* create(i32 width, i32 height, f32 headroom);
    static void  resize(i32 width, i32 height);
    /* The headroom the display gives now, polled at most twice a second */
    static f32   granted();
    static void  release();
};

} // namespace android

namespace jnipp {

extern android::ScopedJNI* SwapJNI(android::ScopedJNI* jniScope);

extern JavaVM* GetVM();

} // namespace jnipp
