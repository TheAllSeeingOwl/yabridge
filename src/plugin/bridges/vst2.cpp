// yabridge: a Wine plugin bridge
// Copyright (C) 2020-2026 Robbert van der Helm
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <https://www.gnu.org/licenses/>.

#include "vst2.h"

#include "../../common/communication/vst2.h"
#include "../utils.h"

intptr_t dispatch_proxy(AEffect*, int, int, intptr_t, void*, float);
void process_proxy(AEffect*, float**, float**, int);
void process_replacing_proxy(AEffect*, float**, float**, int);
void process_double_replacing_proxy(AEffect*, double**, double**, int);
void set_parameter_proxy(AEffect*, int, float);
float get_parameter_proxy(AEffect*, int);

/**
 * Fetch the bridge instance stored in an unused pointer from a VST plugin. This
 * is sadly needed as a workaround to avoid using globals since we need free
 * function pointers to interface with the VST C API.
 */
Vst2PluginBridge& get_bridge_instance(const AEffect& plugin) noexcept {
    return *static_cast<Vst2PluginBridge*>(plugin.ptr3);
}

Vst2PluginBridge::Vst2PluginBridge(const ghc::filesystem::path& plugin_path,
                                   audioMasterCallback host_callback)
    : PluginBridge(
          PluginType::vst2,
          plugin_path,
          [](asio::io_context&, const PluginInfo& info) {
              return Vst2Sockets<std::jthread>(
                  generate_endpoint_base(info.native_library_path_.filename()
                                             .replace_extension("")
                                             .string()),
                  true);
          }),
      // All the fields should be zero initialized because
      // `Vst2PluginInstance::vstAudioMasterCallback` from Bitwig's plugin
      // bridge will crash otherwise
      plugin_(),
      host_callback_function_(host_callback),
      logger_(generic_logger_) {
    log_init_message();

    // This will block until all sockets have been connected to by the Wine VST
    // host
    connect_sockets_guarded();

    // Set up all pointers for our `AEffect` struct. We will fill this with data
    // from the VST plugin loaded in Wine at the end of this constructor.
    plugin_.ptr3 = this;
    plugin_.dispatcher = dispatch_proxy;
    plugin_.process = process_proxy;
    plugin_.setParameter = set_parameter_proxy;
    plugin_.getParameter = get_parameter_proxy;
    plugin_.processReplacing = process_replacing_proxy;
    plugin_.processDoubleReplacing = process_double_replacing_proxy;

    // For our communication we use simple threads and blocking operations
    // instead of asynchronous IO since communication has to be handled in
    // lockstep anyway
    host_callback_handler_ = std::jthread([&]() {
        set_realtime_priority(true);
        pthread_setname_np(pthread_self(), "host-callbacks");

        sockets_.plugin_host_callback_.receive_events(
            std::pair<Vst2Logger&, bool>(logger_, false),
            [&](Vst2Event& event, bool /*on_main_thread*/) {
                switch (event.opcode) {
                    // MIDI events sent from the plugin back to the host are
                    // a special case here. They have to sent during the
                    // `processReplacing()` function or else the host will
                    // ignore them. Because of this we'll temporarily save
                    // any MIDI events we receive here, and then we'll
                    // actually send them to the host at the end of the
                    // `process_replacing()` function.
                    case audioMasterProcessEvents: {
                        std::lock_guard lock(incoming_midi_events_mutex_);

                        incoming_midi_events_.push_back(
                            std::get<DynamicVstEvents>(event.payload));

                        return Vst2EventResult{.return_value = 1,
                                               .payload = nullptr,
                                               .value_payload = std::nullopt};
                    } break;
                    // REAPER requires that `audioMasterSizeWindow()` calls are
                    // handled from the GUI thread, which is the thread that
                    // will call `effEditIdle()`. To account for this, we'll
                    // store the last resize request and then only pass it to
                    // the host when it calls `effEditIdle()`.
                    case audioMasterSizeWindow: {
                        std::lock_guard lock(incoming_resize_mutex_);

                        incoming_resize_ = std::pair(event.index, event.value);

                        return Vst2EventResult{.return_value = 1,
                                               .payload = nullptr,
                                               .value_payload = std::nullopt};
                    } break;
                    // HACK: Certain plugins may have undesirable DAW-specific
                    //       behaviour.  Chromaphone 3 for instance has broken
                    //       text input dialogs when using Bitwig. We can work
                    //       around these issues by reporting we're running
                    //       under some other host. We need to do this on the
                    //       plugin side instead of one the Wine side because
                    //       the plugin will likely do this callback during
                    //       initialization, and at that point we will not yet
                    //       have sent the configuration to the plugin.
                    case audioMasterGetProductString: {
                        if (config_.hide_daw) {
                            logger_.log(
                                "The plugin asked for the host's name.");
                            logger_.log(
                                "Reporting \"" +
                                std::string(product_name_override) +
                                "\" instead of the actual host's name.");

                            return Vst2EventResult{
                                .return_value = 1,
                                .payload = product_name_override,
                                .value_payload = std::nullopt};
                        }
                    } break;
                    case audioMasterGetVendorString: {
                        if (config_.hide_daw) {
                            logger_.log(
                                "The plugin asked for the host's vendor.");
                            logger_.log(
                                "Reporting \"" +
                                std::string(vendor_name_override) +
                                "\" instead of the actual host's vendor.");

                            return Vst2EventResult{
                                .return_value = 1,
                                .payload = vendor_name_override,
                                .value_payload = std::nullopt};
                        }
                    } break;
                    case audioMasterDeadBeef:
                        logger_.log("");
                        logger_.log(
                            "   The plugin wants to use REAPER's host vendor");
                        logger_.log(
                            "   extensions which currently aren't supported "
                            "by");
                        logger_.log("   yabridge. Ignoring the request.");
                        logger_.log("");

                        return Vst2EventResult{.return_value = 0,
                                               .payload = nullptr,
                                               .value_payload = std::nullopt};
                        break;
                }

                return passthrough_event(&plugin_, host_callback_function_,
                                         event);
            });
    });

    // Read the plugin's information from the Wine process. This can only be
    // done after we started accepting host callbacks as the plugin will likely
    // call these during its initialization. Any further updates will be sent
    // over the `dispatcher()` socket. This would happen whenever the plugin
    // calls `audioMasterIOChanged()` and after the host calls `effOpen()`.
    try {
        const auto initialization_data =
            sockets_.host_plugin_control_.receive_single<Vst2EventResult>();

        const auto initialized_plugin =
            std::get<AEffect>(initialization_data.payload);
        if (!initialization_data.value_payload) {
            throw std::runtime_error(
                "The Wine plugin host did not report its version");
        }
        const auto host_version =
            std::get<std::string>(*initialization_data.value_payload);
        warn_on_version_mismatch(host_version);

        // After receiving the `AEffect` values we'll want to send the
        // configuration back to complete the startup process
        sockets_.host_plugin_control_.send(config_);

        update_aeffect(plugin_, initialized_plugin);
    } catch (...) {
        // The callback handler has already been started at this point. If the
        // constructor throws now then the derived destructor will not run, so
        // close the sockets explicitly or the handler thread would block on a
        // live Wine host forever while its `jthread` destructor joins it.
        try {
            plugin_host_->terminate();
        } catch (...) {
        }
        io_context_.stop();

        // The destructor, which would join the handler, does not run when the
        // constructor throws, and the handler uses members that are destroyed
        // before it
        if (host_callback_handler_.joinable()) {
            host_callback_handler_.join();
        }
        throw;
    }
}

Vst2PluginBridge::~Vst2PluginBridge() noexcept {
    try {
        // Drop all work make sure all sockets are closed
        plugin_host_->terminate();

        // The `stop()` method will cause the IO context to just drop all of its
        // outstanding work immediately
        io_context_.stop();
    } catch (const std::system_error&) {
        // It could be that the sockets have already been closed or that the
        // process has already exited (at which point we probably won't be
        // executing this, but maybe if all the stars align)
    }

    // The callback handler uses members declared after it, like the incoming
    // MIDI events and resize requests, which would be destroyed before the
    // handler gets joined. Terminating the host above ends the handler's loop.
    if (host_callback_handler_.joinable()) {
        if (host_callback_handler_.get_id() == std::this_thread::get_id()) {
            host_callback_handler_.detach();
        } else {
            host_callback_handler_.join();
        }
    }
}

class DispatchDataConverter : public DefaultDataConverter {
   public:
    DispatchDataConverter(
        std::optional<AudioShmBuffer>& process_buffers,
        std::vector<uint8_t>& chunk_data,
        AEffect& plugin,
        VstRect& editor_rectangle,
        std::array<DynamicSpeakerArrangement, 2>& speaker_arrangements,
        std::string* instance_name) noexcept
        : process_buffers_(process_buffers),
          chunk_(chunk_data),
          plugin_(plugin),
          rect_(editor_rectangle),
          speaker_arrangements_(speaker_arrangements),
          instance_name_(instance_name) {}

    Vst2Event::Payload read_data(const int opcode,
                                 const int index,
                                 const intptr_t value,
                                 const void* data) const override {
        if (instance_name_) {
            return WantsString{};
        }
        // There are some events that need specific structs that we can't simply
        // serialize as a string because they might contain null bytes
        switch (opcode) {
            case effOpen:
                // This should not be needed, but some improperly coded plugins
                // such as the Roland Cloud plugins will initialize part of
                // their `AEffect` only after the host calls `effOpen`, instead
                // of during the initialization.
                return WantsAEffectUpdate{};
                break;
            case effMainsChanged:
                // At this point we'll set up our audio buffers since we (in
                // theory) now know how large they need to be. A value argument
                // of 1 means that audio playback should be initialized.
                // NOTE: Ardour unconditionally calls this with a value of 0
                //       unconditionally when unloading a plugin, even if it has
                //       never initialized audio playback
                if (value == 1) {
                    return WantsAudioShmBufferConfig{};
                } else {
                    return nullptr;
                }
            case effEditGetRect:
                return WantsVstRect();
                break;
            case effEditOpen:
                // The host will have passed us an X11 window handle in the void
                // pointer. In the Wine plugin host we'll create a Win32 window,
                // ask the plugin to embed itself in that and then embed that
                // window into this X11 window handle.
                return reinterpret_cast<size_t>(data);
                break;
            case effGetChunk:
                return WantsChunkBuffer();
                break;
            case effSetChunk: {
                const uint8_t* chunk_data = static_cast<const uint8_t*>(data);

                // When the host passes a chunk it will use the value parameter
                // to tell us its length
                return ChunkData{
                    std::vector<uint8_t>(chunk_data, chunk_data + value)};
            } break;
            case effBeginLoadBank:
            case effBeginLoadProgram:
                return *static_cast<const VstPatchChunkInfo*>(data);
                break;
            case effProcessEvents:
                return DynamicVstEvents(*static_cast<const VstEvents*>(data));
                break;
            case effGetInputProperties:
            case effGetOutputProperties:
                // In this case we can't simply pass an empty marker struct
                // because the host can have already populated this field with
                // data (or at least Bitwig does this)
                return *static_cast<const VstIOProperties*>(data);
                break;
            // HACK: REAPER has recently started using `effVendorSpecific` with
            //       a non-pointer `data` argument, so we need to explicitly
            //       handle this
            case effVendorSpecific:
                if (index == effSetSpeakerArrangement) {
                    return static_cast<native_size_t>(
                        reinterpret_cast<size_t>(data));
                } else {
                    return DefaultDataConverter::read_data(opcode, index, value,
                                                           data);
                }
                break;
            case effGetParameterProperties:
                return *static_cast<const VstParameterProperties*>(data);
                break;
            case effGetMidiKeyName:
                return *static_cast<const VstMidiKeyName*>(data);
                break;
            case effSetSpeakerArrangement:
                // This is the output speaker configuration, the `read_value()`
                // method below reads the input speaker configuration
                return DynamicSpeakerArrangement(
                    *static_cast<const VstSpeakerArrangement*>(data));
                break;
            case effGetSpeakerArrangement:
                // Unlike the set call, `data` and `value` point to
                // `VstSpeakerArrangement*` variables here, which the plugin
                // sets. They used to be read as arrangements.
                return WantsSpeakerArrangement{};
                break;
            // Any VST host I've encountered has properly zeroed out these their
            // string buffers, but we'll add a list of opcodes that should
            // return a string just in case `DefaultDataConverter::read()` can't
            // figure it out.
            case effGetProgramName:
            case effGetParamLabel:
            case effGetParamDisplay:
            case effGetParamName:
            case effGetProgramNameIndexed:
            case effGetEffectName:
            case effGetVendorString:
            case effGetProductString:
            case effShellGetNextPlugin:
                return WantsString{};
                break;
            // NOTE: We needed to explicitly handle `audioMasterWantMidi()` on
            //       the Wine side because UVI Plugsound Free would pass garbage
            //       data to `data`, which would of course trigger a segfault
            //       when yabridge would try to read from it. Even though no
            //       Linux hosts do such a thing, we'll do something similar
            //       here just to be consistent.
            case effClose:
            case effSetProgram:
            case effGetProgram:
            case effSetSampleRate:
            case effSetBlockSize:
            case effEditClose:
            case effEditIdle:
            case effCanBeAutomated:
            case effGetPlugCategory:
            case effGetVendorVersion:
            case effGetTailSize:
            case effIdle:
            case effGetVstVersion:
            case effBeginSetProgram:
            case effEndSetProgram:
            case effStartProcess:
            case effStopProcess:
            case effSetProcessPrecision:
                return nullptr;
            default:
                return DefaultDataConverter::read_data(opcode, index, value,
                                                       data);
                break;
        }
    }

    std::optional<Vst2Event::Payload> read_value(
        const int opcode,
        const intptr_t value) const override {
        switch (opcode) {
            case effSetSpeakerArrangement:
                // These two events are special in that they pass a pointer to
                // the output speaker configuration through the `data`
                // parameter, but then they also pass a pointer to the input
                // speaker configuration through the `value` parameter. This is
                // the only event that does this.
                return DynamicSpeakerArrangement(
                    *static_cast<const VstSpeakerArrangement*>(
                        reinterpret_cast<void*>(value)));
                break;
            case effGetSpeakerArrangement:
                // See `read_data()`
                return WantsSpeakerArrangement{};
                break;
            default:
                return DefaultDataConverter::read_value(opcode, value);
                break;
        }
    }

    void write_data(const int opcode,
                    void* data,
                    const Vst2EventResult& response) const override {
        if (instance_name_) {
            if (response.return_value == reaper_instance_name_supported) {
                auto** out = static_cast<const char**>(data);
                if (const auto* name =
                        std::get_if<ChunkData>(&response.payload)) {
                    instance_name_->assign(name->buffer.begin(),
                                           name->buffer.end());
                    *out = instance_name_->c_str();
                } else {
                    *out = nullptr;
                }
            }
            return;
        }
        switch (opcode) {
            case effOpen: {
                // Update our `AEffect` object one last time for improperly
                // coded late initialing plugins. Hopefully the host will see
                // that the object is updated because these plugins don't send
                // any notification about this.
                const auto& updated_plugin =
                    std::get<AEffect>(response.payload);
                update_aeffect(plugin_, updated_plugin);
            } break;
            case effMainsChanged: {
                if (const auto* audio_buffer_config =
                        std::get_if<AudioShmBuffer::Config>(
                            &response.payload)) {
                    if (!process_buffers_) {
                        process_buffers_.emplace(*audio_buffer_config);
                    } else {
                        process_buffers_->resize(*audio_buffer_config);
                    }
                }
            } break;
            case effEditGetRect: {
                // Either the plugin will have returned (a pointer to) their
                // editor dimensions, or they will not have written anything.
                if (std::holds_alternative<std::nullptr_t>(response.payload)) {
                    return;
                }

                const auto& new_rect = std::get<VstRect>(response.payload);
                rect_ = new_rect;

                *static_cast<VstRect**>(data) = &rect_;
            } break;
            case effGetChunk: {
                // Write the chunk data to some publically accessible place in
                // `Vst2PluginBridge` and write a pointer to that struct to the
                // data pointer
                const auto& buffer =
                    std::get<ChunkData>(response.payload).buffer;
                chunk_.assign(buffer.begin(), buffer.end());

                *static_cast<uint8_t**>(data) = chunk_.data();
            } break;
            case effGetInputProperties:
            case effGetOutputProperties: {
                // These opcodes pass the plugin some empty struct through the
                // data parameter that the plugin then fills with flags and
                // other data to describe an input or output channel.
                const auto& properties =
                    std::get<VstIOProperties>(response.payload);

                *static_cast<VstIOProperties*>(data) = properties;
            } break;
            case effGetParameterProperties: {
                // Same as the above
                const auto& properties =
                    std::get<VstParameterProperties>(response.payload);

                *static_cast<VstParameterProperties*>(data) = properties;
            } break;
            case effGetMidiKeyName: {
                // Ditto
                const auto& properties =
                    std::get<VstMidiKeyName>(response.payload);

                *static_cast<VstMidiKeyName*>(data) = properties;
            } break;
            case effGetSpeakerArrangement:
                // The plugin pointed the out-parameter at its output
                // arrangement, or left it null. The host gets a pointer to a
                // copy this bridge keeps until the next call. The input
                // arrangement is handled in `write_value()`.
                write_speaker_arrangement(response.payload,
                                          speaker_arrangements_[1], data);
                break;
            default:
                DefaultDataConverter::write_data(opcode, data, response);
                break;
        }
    }

    intptr_t return_value(const int opcode,
                          const intptr_t original) const override {
        return DefaultDataConverter::return_value(opcode, original);
    }

    void write_value(const int opcode,
                     intptr_t value,
                     const Vst2EventResult& response) const override {
        switch (opcode) {
            case effGetSpeakerArrangement:
                // Same as the above, for the input arrangement
                if (response.value_payload) {
                    write_speaker_arrangement(*response.value_payload,
                                              speaker_arrangements_[0],
                                              reinterpret_cast<void*>(value));
                }
                break;
            default:
                return DefaultDataConverter::write_value(opcode, value,
                                                         response);
                break;
        }
    }

   private:
    /**
     * Point one of the host's `VstSpeakerArrangement*` out-parameters at a
     * copy of the arrangement the plugin returned, or at null.
     */
    static void write_speaker_arrangement(
        const Vst2EventResult::Payload& payload,
        DynamicSpeakerArrangement& storage,
        void* out_pointer) {
        if (!out_pointer) {
            return;
        }

        auto& output = *static_cast<VstSpeakerArrangement**>(out_pointer);
        if (const auto* arrangement =
                std::get_if<DynamicSpeakerArrangement>(&payload)) {
            storage = *arrangement;
            output = &storage.as_c_speaker_arrangement();
        } else {
            output = nullptr;
        }
    }

    std::optional<AudioShmBuffer>& process_buffers_;
    std::vector<uint8_t>& chunk_;
    AEffect& plugin_;
    VstRect& rect_;
    std::array<DynamicSpeakerArrangement, 2>& speaker_arrangements_;
    std::string* instance_name_;
};

intptr_t Vst2PluginBridge::dispatch(AEffect* /*plugin*/,
                                    int opcode,
                                    int index,
                                    intptr_t value,
                                    void* data,
                                    float option) {
    // HACK: Ardour 5.X has a bug in its VST implementation where it calls the
    //       plugin's dispatcher before the plugin has even finished
    //       initializing. This has been fixed back in 2018, but there has not
    //       been a release that contains the fix yet. This should be removed
    //       once Ardour 6.0 gets released.
    //       https://tracker.ardour.org/view.php?id=7668
    if (plugin_.magic == 0) [[unlikely]] {
        logger_.log_event(true, opcode, index, value, nullptr, option,
                          std::nullopt);
        logger_.log(
            "   Warning: The host has dispatched an event before the plugin "
            "has finished initializing, ignoring the event. (are we running "
            "Ardour 5.X?)");
        logger_.log_event_response(true, opcode, 0, nullptr, std::nullopt);
        return 0;
    }

    // A chunk that is too large to be sent would take the host down in the
    // serializer, so it gets refused here instead
    if (opcode == effSetChunk &&
        (value < 0 || static_cast<size_t>(value) > binary_buffer_size))
        [[unlikely]] {
        logger_.log_event(true, opcode, index, value, nullptr, option,
                          std::nullopt);
        logger_.log(
            "   Warning: The host passed a chunk that is too large to be "
            "bridged, ignoring the event.");
        logger_.log_event_response(true, opcode, 0, nullptr, std::nullopt);
        return 0;
    }

    // Once the Wine plugin host has died there's nobody left to answer, so
    // everything except for `effClose` gets a `0`. `effEditGetRect` should
    // still point to a rectangle in case the host doesn't check the result.
    if (host_died() && opcode != effClose) [[unlikely]] {
        // Hosts may read output buffers even when the return value indicates
        // that the query failed, so initialize the ones we know about instead
        // of leaving stale stack data there.
        switch (opcode) {
            case effGetProgramName:
            case effGetParamLabel:
            case effGetParamDisplay:
            case effGetParamName:
            case effGetProgramNameIndexed:
            case effGetEffectName:
            case effGetVendorString:
            case effGetProductString:
            case effShellGetNextPlugin:
                if (data) {
                    static_cast<char*>(data)[0] = '\0';
                }
                break;
            case effGetChunk:
                if (data) {
                    *static_cast<uint8_t**>(data) = nullptr;
                }
                break;
            case effGetInputProperties:
            case effGetOutputProperties:
                if (data) {
                    *static_cast<VstIOProperties*>(data) = VstIOProperties{};
                }
                break;
            case effGetParameterProperties:
                if (data) {
                    *static_cast<VstParameterProperties*>(data) =
                        VstParameterProperties{};
                }
                break;
            case effGetMidiKeyName:
                if (data) {
                    // The host passes the program and key indices in this
                    // struct. Only clear the name field, leaving those input
                    // fields intact.
                    constexpr size_t key_name_offset = 2 * sizeof(int32_t);
                    constexpr size_t key_name_length = 64;
                    std::fill_n(reinterpret_cast<char*>(data) + key_name_offset,
                                key_name_length, '\0');
                }
                break;
            case effEditGetRect:
                if (data) {
                    *static_cast<VstRect**>(data) = &editor_rectangle_;
                }
                break;
            case effGetSpeakerArrangement:
                // Both out-parameters get a null arrangement
                if (data) {
                    *static_cast<VstSpeakerArrangement**>(data) = nullptr;
                }
                if (value) {
                    *reinterpret_cast<VstSpeakerArrangement**>(value) = nullptr;
                }
                break;
            default:
                break;
        }

        return 0;
    }

    std::string* instance_name = nullptr;
    if (is_reaper_instance_name(opcode, index, value)) {
        if (!data) {
            return 0;
        }
        std::lock_guard lock(instance_names_mutex_);
        instance_name = &instance_names_[std::this_thread::get_id()];
    }

    DispatchDataConverter converter(process_buffers_, chunk_data_, plugin_,
                                    editor_rectangle_, speaker_arrangements_,
                                    instance_name);

    switch (opcode) {
        case effProcessEvents: {
            // These are sent along with the next audio block instead of in a
            // round trip of their own. See `Vst2ProcessRequest::midi_events`.
            if (!data) [[unlikely]] {
                return 0;
            }

            DynamicVstEvents events(*static_cast<const VstEvents*>(data));
            if (logger_.logger_.verbosity_ >= Logger::Verbosity::all_events)
                [[unlikely]] {
                logger_.log_event(true, opcode, index, value, events, option,
                                  std::nullopt);
                logger_.log_event_response(true, opcode, 1, nullptr,
                                           std::nullopt);
            }

            std::lock_guard lock(pending_midi_events_mutex_);
            // A host that sends events without ever processing audio would
            // otherwise make this grow without bounds
            if (pending_midi_events_.size() >= max_pending_midi_event_lists)
                [[unlikely]] {
                return 0;
            }
            pending_midi_events_.push_back(std::move(events));

            return 1;
        } break;
        case effClose: {
            // Allow the plugin to handle its own shutdown, and then terminate
            // the process. Because terminating the Wine process will also
            // forcefully close all open sockets this will also terminate our
            // handler thread.
            intptr_t return_value = 0;
            try {
                // TODO: Add some kind of timeout?
                return_value = sockets_.host_plugin_dispatch_.send_event(
                    converter, std::pair<Vst2Logger&, bool>(logger_, true),
                    opcode, index, value, data, option);
            } catch (const std::system_error&) {
                // Thrown when the socket gets closed because the VST plugin
                // loaded into the Wine process crashed during shutdown
                logger_.log("The plugin crashed during shutdown, ignoring");
            }

            delete this;

            return return_value;
        }; break;
        case effEditIdle: {
            // This is the only place where we'll deviate from yabridge's
            // 'one-to-one passthrough' philosophy. While in practice we can
            // just pass through `effEditIdle` and we have been doing so until
            // yabridge 3.x, in reality it's much more practical to just run
            // this on a Win32 timer. We would either need to run `effEditIdle`
            // from a non-GUI thread (which could cause issues), or we would
            // need a timer anyways to proc the function when the GUI is being
            // blocked by for instance an open dropdown.
            logger_.log_event(true, opcode, index, value, nullptr, option,
                              std::nullopt);

            // REAPER requires `audioMasterSizeWindow()` calls to be done from
            // the GUI thread. In every other host this doesn't make a
            // difference, but in REAPER the FX window only resizes when this is
            // called from here.
            {
                std::unique_lock lock(incoming_resize_mutex_);
                if (incoming_resize_) {
                    const auto [width, height] = *incoming_resize_;
                    incoming_resize_.reset();
                    lock.unlock();

                    host_callback_function_(&plugin_, audioMasterSizeWindow,
                                            width, height, nullptr, 0.0);
                }
            }

            logger_.log_event_response(true, opcode, 0, nullptr, std::nullopt);
            return 0;
        }; break;
        case effCanDo: {
            const std::string query(static_cast<const char*>(data));

            // NOTE: If the plugins returns `0xbeefXXXX` to this query, then
            //       REAPER will pass a libSwell handle rather than an X11
            //       window ID to `effEditOpen`. This is of course not going to
            //       work when the GUI is handled using Wine so we'll ignore it.
            if (query == "hasCockosViewAsConfig") {
                logger_.log_event(true, opcode, index, value, query, option,
                                  std::nullopt);

                logger_.log("");
                logger_.log(
                    "   The host has requested libSwell GUI support, which is");
                logger_.log("   not supported when using Wine.");
                logger_.log(
                    "   You can safely ignore this message; this is normal");
                logger_.log("   when using REAPER.");
                logger_.log("");

                logger_.log_event_response(true, opcode, -1, nullptr,
                                           std::nullopt);
                return -1;
            }

            // Remember whether the plugin implements PreSonus' gain reduction
            // API, so the per-block query below can be answered locally
            if (query == "supportsGainReductionInfo") {
                intptr_t result = 0;
                with_live_host([&]() {
                    result = sockets_.host_plugin_dispatch_.send_event(
                        converter, std::pair<Vst2Logger&, bool>(logger_, true),
                        opcode, index, value, data, option);
                });
                gain_reduction_support_ = result == 1
                                              ? GainReductionSupport::yes
                                              : GainReductionSupport::no;
                return result;
            }
        } break;
        case effVendorSpecific: {
            // HACK: REAPER asks for the gain reduction ('PreS', 'GRdB') from
            //       its audio thread on every processing cycle, even for
            //       plugins that don't support it. Passing that through means
            //       the audio thread waits for the Wine GUI thread, which
            //       causes dropouts whenever the plugin's GUI is busy. This is
            //       only answered locally if the host already asked the plugin
            //       and it said it doesn't support the API.
            constexpr intptr_t presonus_id = 0x50726553;        // 'PreS'
            constexpr intptr_t gain_reduction_id = 0x47526442;  // 'GRdB'
            if (index == presonus_id && value == gain_reduction_id &&
                gain_reduction_support_ == GainReductionSupport::no) {
                logger_.log_event(true, opcode, index, value, nullptr, option,
                                  std::nullopt);
                logger_.log_event_response(true, opcode, 0, nullptr,
                                           std::nullopt);
                return 0;
            }
        } break;
    }

    // We don't reuse any buffers here like we do for audio processing. This
    // would be useful for chunk data, but since that's only needed when saving
    // and loading plugin state it's much better to have bitsery or our
    // receiving function temporarily allocate a large enough buffer rather than
    // to have a bunch of allocated memory sitting around doing nothing.
    intptr_t result = 0;
    with_live_host([&]() {
        result = sockets_.host_plugin_dispatch_.send_event(
            converter, std::pair<Vst2Logger&, bool>(logger_, true), opcode,
            index, value, data, option);
    });

    return result;
}

template <typename T, bool replacing>
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
void Vst2PluginBridge::do_process(T** inputs, T** outputs, int sample_frames) {
    // Without the Wine plugin host there's nothing left to process. This has to
    // come first, since `effMainsChanged` may never have set up
    // `process_buffers_`.
    if (host_died()) [[unlikely]] {
        write_silence<T, replacing>(outputs, sample_frames);
        return;
    }

    // During audio processing we'll write the inputs to shared memory buffers,
    // and we'll then send this request alongside it with additional information
    // needed to process audio
    Vst2ProcessRequest request{};

    // To prevent unnecessary bridging overhead, we'll send the time information
    // together with the buffers because basically every plugin needs this
    // NOTE: Apparently the value parameter here is a bitfield controlling which
    //       for which transport information gets populated, and Ardour is the
    //       only DAW that uses this. Since those flags aren't part of the
    //       VeSTige headers, let's just set all of them!
    const VstTimeInfo* returned_time_info =
        reinterpret_cast<const VstTimeInfo*>(
            host_callback_function_(&plugin_, audioMasterGetTime, 0,
                                    ~static_cast<intptr_t>(0), nullptr, 0.0));
    if (returned_time_info) {
        request.current_time_info = *returned_time_info;
    } else {
        request.current_time_info.reset();
    }

    // Some plugisn also ask for the current process level, so we'll prefetch
    // that information as well
    request.current_process_level = static_cast<int>(host_callback_function_(
        &plugin_, audioMasterGetCurrentProcessLevel, 0, 0, nullptr, 0.0));

    // We'll synchronize the scheduling priority of the audio thread on the Wine
    // plugin host with that of the host's audio thread every once in a while
    const time_t now = time(nullptr);
    if (now > last_audio_thread_priority_synchronization_ +
                  audio_thread_priority_synchronization_interval) {
        request.new_realtime_priority = get_realtime_priority();
        last_audio_thread_priority_synchronization_ = now;
    } else {
        request.new_realtime_priority.reset();
    }

    // We reuse this audio buffers object both for the request and the response
    // to avoid unnecessary allocations. The inputs and outputs arrays should be
    // `[num_inputs][sample_frames]` and `[num_outputs][sample_frames]` floats
    // large respectfully.

    // As an optimization we don't send the actual audio buffers as part of the
    // request. Instead, we'll write the audio to a shared memory object. In
    // that object we've already predetermined the starting positions for each
    // audio channel, but we'll still need this double precision flag so we know
    // which function to call on the Wine side (since the host might mix these
    // two up even though it really shouldn't do that and some plugins won't be
    // able to handle that)
    request.sample_frames = sample_frames;
    if constexpr (std::is_same_v<T, double>) {
        request.double_precision = true;
    } else {
        static_assert(std::is_same_v<T, float>);
    }

    // The host should have called `effMainsChanged()` before sending audio to
    // process, and a block should not be larger than what it announced with
    // `effSetBlockSize()`, in the precision it announced. Copying a block that
    // breaks either rule would run past the end of the shared audio buffers,
    // so such a block is answered with silence instead.
    if (!process_buffers_ || sample_frames < 0 ||
        static_cast<size_t>(sample_frames) * sizeof(T) >
            process_buffers_->config_.channel_size) [[unlikely]] {
        write_silence<T, replacing>(outputs, sample_frames);
        return;
    }

    // The plugin may change its channel counts through `audioMasterIOChanged()`
    // from another thread, while the shared buffers keep the layout from the
    // last `effMainsChanged()`. Only the channels both agree on are copied.
    const int num_inputs =
        std::min(plugin_.numInputs,
                 static_cast<int>(process_buffers_->num_input_channels(0)));
    const int num_outputs =
        std::min(plugin_.numOutputs,
                 static_cast<int>(process_buffers_->num_output_channels(0)));
    for (int channel = 0; channel < num_inputs; channel++) {
        T* input_channel = process_buffers_->input_channel_ptr<T>(0, channel);
        std::copy_n(inputs[channel], sample_frames, input_channel);
    }

    // The MIDI events for this block go along with the request. Swapping the
    // lists, and swapping the emptied one back below, keeps reusing the same
    // memory instead of allocating on every block.
    {
        std::lock_guard lock(pending_midi_events_mutex_);
        request.midi_events.swap(pending_midi_events_);
    }

    // After writing audio to the shared memory buffers, we'll send the
    // processing request parameters to the Wine plugin host so it can start
    // processing audio. This is why we don't need any explicit synchronisation.
    const bool processed = with_live_host([&]() {
        sockets_.host_plugin_process_replacing_.send(request);

        // The response arrives once processing has finished, at which point
        // the audio has been written to our buffers. It carries the MIDI
        // events the plugin sent during the block.
        sockets_.host_plugin_process_replacing_.receive_single(
            process_response_, process_response_buffer_);
    });

    request.midi_events.clear();
    {
        std::lock_guard lock(pending_midi_events_mutex_);
        if (pending_midi_events_.empty()) {
            pending_midi_events_.swap(request.midi_events);
        }
    }
    if (!processed) [[unlikely]] {
        write_silence<T, replacing>(outputs, sample_frames);
        return;
    }

    for (int channel = 0; channel < num_outputs; channel++) {
        const T* output_channel =
            process_buffers_->output_channel_ptr<T>(0, channel);

        if constexpr (replacing) {
            std::copy_n(output_channel, sample_frames, outputs[channel]);
        } else {
            // The old `process()` function expects the plugin to add its output
            // to the accumulated values in `outputs`. Since no host is ever
            // going to call this anyways we won't even bother with a separate
            // implementation and we'll just add `processReplacing()` results to
            // `outputs`.
            // We could use `std::execution::unseq` here but that would require
            // linking to TBB and since this probably won't ever be used anyways
            // that's a bit of a waste.
            std::transform(output_channel, output_channel + sample_frames,
                           outputs[channel], outputs[channel],
                           [](const T& new_value, T& current_value) -> T {
                               return new_value + current_value;
                           });
        }
    }

    // Plugins are allowed to send MIDI events during processing using a host
    // callback. These have to be processed during the actual
    // `processReplacing()` function or else the host will ignore them. To
    // prevent these events from getting delayed by a sample we'll process them
    // after the plugin is done processing audio rather than during the time
    // we're still waiting on the plugin.
    // The events the plugin sent during this block come with the response.
    // Events it sent from other threads in the meantime still arrive through
    // the host callback socket and are passed on here as well.
    for (DynamicVstEvents& events : process_response_.midi_events) {
        host_callback_function_(&plugin_, audioMasterProcessEvents, 0, 0,
                                &events.as_c_events(), 0.0);
    }
    process_response_.midi_events.clear();

    std::lock_guard lock(incoming_midi_events_mutex_);
    for (DynamicVstEvents& events : incoming_midi_events_) {
        host_callback_function_(&plugin_, audioMasterProcessEvents, 0, 0,
                                &events.as_c_events(), 0.0);
    }

    incoming_midi_events_.clear();
}

template <typename T, bool replacing>
void Vst2PluginBridge::write_silence(T** outputs, int sample_frames) {
    // The accumulating `process()` should leave the host's buffers alone
    if constexpr (replacing) {
        for (int channel = 0; channel < plugin_.numOutputs; channel++) {
            std::fill_n(outputs[channel], sample_frames, static_cast<T>(0));
        }
    }
}

void Vst2PluginBridge::process(AEffect* /*plugin*/,
                               float** inputs,
                               float** outputs,
                               int sample_frames) {
    // Technically either `Vst2PluginBridge::process()` or
    // `Vst2PluginBridge::process_replacing()` could actually call the other
    // function on the plugin depending on what the plugin supports.
    logger_.log_trace([]() { return ">> process() :: start"; });
    do_process<float, false>(inputs, outputs, sample_frames);
    logger_.log_trace([]() { return "   process() :: end"; });
}

void Vst2PluginBridge::process_replacing(AEffect* /*plugin*/,
                                         float** inputs,
                                         float** outputs,
                                         int sample_frames) {
    logger_.log_trace([]() { return ">> processReplacing() :: start"; });
    do_process<float, true>(inputs, outputs, sample_frames);
    logger_.log_trace([]() { return "   processReplacing() :: end"; });
}

void Vst2PluginBridge::process_double_replacing(AEffect* /*plugin*/,
                                                double** inputs,
                                                double** outputs,
                                                int sample_frames) {
    logger_.log_trace([]() { return ">> processDoubleReplacing() :: start"; });
    do_process<double, true>(inputs, outputs, sample_frames);
    logger_.log_trace([]() { return "   processDoubleReplacing() :: end"; });
}

float Vst2PluginBridge::get_parameter(AEffect* /*plugin*/, int index) {
    logger_.log_get_parameter(index);

    const Parameter request{index, std::nullopt};
    ParameterResult response;

    // Prevent race conditions from `getParameter()` and `setParameter()` being
    // called at the same time since  they share the same socket
    const bool received = with_live_host([&]() {
        std::lock_guard lock(parameters_mutex_);
        sockets_.host_plugin_parameters_.send(request);

        response =
            sockets_.host_plugin_parameters_.receive_single<ParameterResult>();
    });
    // An answer without a value would be a protocol error, but it must not be
    // undefined behavior on the audio thread
    if (!received || !response.value) [[unlikely]] {
        return 0.0f;
    }

    logger_.log_get_parameter_response(*response.value);

    return *response.value;
}

void Vst2PluginBridge::set_parameter(AEffect* /*plugin*/,
                                     int index,
                                     float value) {
    logger_.log_set_parameter(index, value);

    const Parameter request{index, value};
    ParameterResult response;

    with_live_host([&]() {
        std::lock_guard lock(parameters_mutex_);
        sockets_.host_plugin_parameters_.send(request);

        response =
            sockets_.host_plugin_parameters_.receive_single<ParameterResult>();
    });

    // The response carries no value, it only acknowledges the call
    logger_.log_set_parameter_response();
}

// The below functions are proxy functions for the methods defined in
// `Bridge.cpp`

intptr_t dispatch_proxy(AEffect* plugin,
                        int opcode,
                        int index,
                        intptr_t value,
                        void* data,
                        float option) {
    return get_bridge_instance(*plugin).dispatch(plugin, opcode, index, value,
                                                 data, option);
}

void process_proxy(AEffect* plugin,
                   float** inputs,
                   float** outputs,
                   int sample_frames) {
    return get_bridge_instance(*plugin).process(plugin, inputs, outputs,
                                                sample_frames);
}

void process_replacing_proxy(AEffect* plugin,
                             float** inputs,
                             float** outputs,
                             int sample_frames) {
    return get_bridge_instance(*plugin).process_replacing(
        plugin, inputs, outputs, sample_frames);
}

void process_double_replacing_proxy(AEffect* plugin,
                                    double** inputs,
                                    double** outputs,
                                    int sample_frames) {
    return get_bridge_instance(*plugin).process_double_replacing(
        plugin, inputs, outputs, sample_frames);
}

void set_parameter_proxy(AEffect* plugin, int index, float value) {
    return get_bridge_instance(*plugin).set_parameter(plugin, index, value);
}

float get_parameter_proxy(AEffect* plugin, int index) {
    return get_bridge_instance(*plugin).get_parameter(plugin, index);
}
