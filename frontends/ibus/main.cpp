#include "ibus_mokz_engine.hpp"

#include <csignal>
#include <cstring>
#include <glib-unix.h>
#include <ibus.h>
#include <iostream>

#ifndef MOKZ_IBUS_EXEC_PATH
#define MOKZ_IBUS_EXEC_PATH "/usr/libexec/ibus-engine-mokz"
#endif

#ifndef MOKZ_VERSION
#error "MOKZ_VERSION must be defined by CMake"
#endif

namespace {

void printComponentXml() {
    std::cout
        << "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
        << "<component>\n"
        << "    <name>org.freedesktop.IBus.Mokz</name>\n"
        << "    <description>Mokz Japanese Input Method Component</description>\n"
        << "    <exec>" << MOKZ_IBUS_EXEC_PATH << " --ibus</exec>\n"
        << "    <version>" << MOKZ_VERSION << "</version>\n"
        << "    <author>Mokz Contributors</author>\n"
        << "    <license>MIT</license>\n"
        << "    <homepage>https://github.com/kuwafu/mokz</homepage>\n"
        << "    <textdomain>ibus-mokz</textdomain>\n"
        << "\n"
        << "    <engines>\n"
        << "        <engine>\n"
        << "            <name>mokz</name>\n"
        << "            <language>ja</language>\n"
        << "            <license>MIT</license>\n"
        << "            <author>Mokz Contributors</author>\n"
        << "            <icon>input-keyboard</icon>\n"
        << "            <layout>default</layout>\n"
        << "            <longname>Mokz</longname>\n"
        << "            <description>Mokz Japanese Input Method</description>\n"
        << "            <rank>90</rank>\n"
        << "            <symbol>あ</symbol>\n"
        << "        </engine>\n"
        << "    </engines>\n"
        << "</component>\n";
}

void onBusDisconnected(IBusBus*, gpointer) {
    ibus_quit();
}

gboolean onUnixSignal(gpointer userData) {
    // M-7: G_SOURCE_REMOVE 返却で GLib 側が当該 GSource を自動解除するため、
    // 呼び出し元のソース ID を 0 化して終了時の g_source_remove() 二重解除を防ぐ。
    if (auto* sourceId = static_cast<guint*>(userData)) {
        *sourceId = 0u;
    }
    ibus_quit();
    return G_SOURCE_REMOVE;
}

} // namespace

int main(int argc, char* argv[]) {
    bool byIbus   = false;
    bool printXml = false;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--ibus") == 0 || std::strcmp(argv[i], "-i") == 0) {
            byIbus = true;
        } else if (std::strcmp(argv[i], "--xml") == 0 || std::strcmp(argv[i], "-x") == 0) {
            printXml = true;
        } else if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
            std::cout << "Usage: ibus-engine-mokz [--ibus | --xml]\n"
                      << "  --ibus, -i   Run as IBus daemon-launched engine\n"
                      << "  --xml,  -x   Print IBus component XML and exit\n";
            return 0;
        } else {
            std::cerr << "Unknown option: " << argv[i] << "\n";
            return 1;
        }
    }

    if (printXml) {
        printComponentXml();
        return 0;
    }

    ibus_init();

    // プロセス内で 1 度だけ EngineRuntime をシングルトン初期化（全入力コンテキストで mmap 辞書を共有）
    (void)mokz::ibus_fe::initSharedEngineRuntime();

    IBusBus* bus = ibus_bus_new();
    if (!bus || !ibus_bus_is_connected(bus)) {
        g_warning("[ibus-engine-mokz] Cannot connect to IBus daemon");
        if (bus) g_object_unref(bus);
        mokz::ibus_fe::shutdownSharedEngineRuntime();
        return 1;
    }

    g_signal_connect(bus, "disconnected", G_CALLBACK(onBusDisconnected), nullptr);
    guint sigTermId = 0u;
    guint sigIntId  = 0u;
    sigTermId = g_unix_signal_add(SIGTERM, onUnixSignal, &sigTermId);
    sigIntId  = g_unix_signal_add(SIGINT, onUnixSignal, &sigIntId);

    auto removeSignalSources = [&]() {
        if (sigTermId != 0u) {
            const guint id = sigTermId;
            sigTermId      = 0u;
            g_source_remove(id);
        }
        if (sigIntId != 0u) {
            const guint id = sigIntId;
            sigIntId       = 0u;
            g_source_remove(id);
        }
    };

    GDBusConnection* conn    = ibus_bus_get_connection(bus);
    IBusFactory*     factory = conn ? ibus_factory_new(conn) : nullptr;
    if (!factory) {
        g_warning("[ibus-engine-mokz] Failed to create IBusFactory");
        removeSignalSources();
        mokz::ibus_fe::shutdownSharedEngineRuntime();
        g_object_unref(bus);
        return 1;
    }
    g_object_ref_sink(factory);
    ibus_factory_add_engine(factory, "mokz", IBUS_TYPE_MOKZ_ENGINE);

    if (byIbus) {
        const guint32 reply = ibus_bus_request_name(bus, "org.freedesktop.IBus.Mokz", 0);
        if (reply == 0u) {
            g_warning("[ibus-engine-mokz] Failed to request bus name org.freedesktop.IBus.Mokz");
        }
    } else {
        IBusComponent* component = ibus_component_new(
            "org.freedesktop.IBus.Mokz",
            "Mokz Japanese Input Method Component",
            MOKZ_VERSION,
            "MIT",
            "Mokz Contributors",
            "https://github.com/kuwafu/mokz",
            MOKZ_IBUS_EXEC_PATH " --ibus",
            "ibus-mokz");
        if (component) {
            g_object_ref_sink(component);
            IBusEngineDesc* desc = ibus_engine_desc_new(
                "mokz",
                "Mokz",
                "Mokz Japanese Input Method",
                "ja",
                "MIT",
                "Mokz Contributors",
                "input-keyboard",
                "default");
            if (desc) {
                ibus_component_add_engine(component, desc);
            }
            ibus_bus_register_component(bus, component);
            g_object_unref(component);
        }
    }

    ibus_main();

    removeSignalSources();

    mokz::ibus_fe::shutdownSharedEngineRuntime();
    g_object_unref(factory);
    g_object_unref(bus);
    return 0;
}
