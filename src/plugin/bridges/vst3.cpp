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

#include "vst3.h"

#include <cstring>
#include <limits>

#include <pluginterfaces/base/ustring.h>

#include "../../common/serialization/vst3-impls/context-menu-target.h"
#include "../../common/serialization/vst3.h"
#include "vst3-impls/plugin-proxy.h"
#ifdef WITH_ARA
#include "vst3-impls/ara-document-controller-proxy.h"
#endif

using namespace std::literals::string_literals;

/**
 * Get the object behind one of the host's interface pointers for a callback.
 * The host may have taken the object away again while the plugin still makes
 * callbacks to it, for instance with
 * `IEditController::setComponentHandler(nullptr)` while it is closing. In that
 * case this throws, and the callback gets answered with a default response
 * instead of the host application crashing on a null pointer.
 */
template <typename Ptr>
auto& required_host_object(const Ptr& ptr) {
    if (!ptr) {
        throw std::runtime_error(
            "The host object for this callback is no longer available");
    }

    return *ptr.get();
}

#ifdef WITH_ARA
/**
 * The ARA host callbacks the spec only allows during particular document
 * controller calls: audio readers and content readers during the calls that
 * create or update the object or `endEditing()`, and the archive functions
 * during the store and restore calls. They run on the host thread that waits
 * in that call when there is one. Reading audio samples is allowed from any
 * thread and is not in this list, and neither are the playback requests.
 */
template <typename T>
constexpr bool ara_callback_runs_on_calling_thread =
    std::is_same_v<T, YaAra::HostCallback::GetArchiveSize> ||
    std::is_same_v<T, YaAra::HostCallback::ReadBytesFromArchive> ||
    std::is_same_v<T, YaAra::HostCallback::WriteBytesToArchive> ||
    std::is_same_v<T, YaAra::HostCallback::NotifyDocumentArchivingProgress> ||
    std::is_same_v<T, YaAra::HostCallback::NotifyDocumentUnarchivingProgress> ||
    std::is_same_v<T, YaAra::HostCallback::GetDocumentArchiveID> ||
    std::is_same_v<T, YaAra::HostCallback::IsMusicalContextContentAvailable> ||
    std::is_same_v<T, YaAra::HostCallback::GetMusicalContextContentGrade> ||
    std::is_same_v<T, YaAra::HostCallback::CreateMusicalContextContentReader> ||
    std::is_same_v<T, YaAra::HostCallback::IsAudioSourceContentAvailable> ||
    std::is_same_v<T, YaAra::HostCallback::GetAudioSourceContentGrade> ||
    std::is_same_v<T, YaAra::HostCallback::CreateAudioSourceContentReader> ||
    std::is_same_v<T, YaAra::HostCallback::GetContentReaderEventCount> ||
    std::is_same_v<T, YaAra::HostCallback::GetContentReaderDataForEvent> ||
    std::is_same_v<T, YaAra::HostCallback::DestroyContentReader> ||
    std::is_same_v<T, YaAra::CreateAudioReader> ||
    std::is_same_v<T, YaAra::DestroyAudioReader>;
#endif

Vst3PluginBridge::Vst3PluginBridge(const ghc::filesystem::path& plugin_path)
    : PluginBridge(
          PluginType::vst3,
          plugin_path,
          [](asio::io_context&, const PluginInfo& info) {
              return Vst3Sockets<std::jthread>(
                  generate_endpoint_base(info.native_library_path_.filename()
                                             .replace_extension("")
                                             .string()),
                  true);
          }),
      logger_(generic_logger_) {
    log_init_message();

    // This will block until all sockets have been connected to by the Wine VST
    // host
    connect_sockets_guarded();

    // Now that communication is set up the Wine host can send callbacks to this
    // bridge class, and we can send control messages to the Wine host. This
    // messaging mechanism is how we relay the VST3 communication protocol. As a
    // first thing, the Wine plugin host will ask us for a copy of the
    // configuration.
    host_callback_handler_ = std::jthread([&]() {
        set_realtime_priority(true);
        pthread_setname_np(pthread_self(), "host-callbacks");

        // Copy one of the host objects a plugin proxy holds, such as its
        // component handler. The proxy map's lock is released before the
        // callback reaches the host. The host may wait for its GUI thread
        // during the callback, and creating or destroying an instance of this
        // plugin on that thread needs the lock exclusively, so holding it here
        // could make both wait forever. The copy keeps the host object alive
        // on its own.
        const auto host_object = [&](size_t instance_id, auto member) {
            const auto& [proxy_object, _] = get_proxy(instance_id);
            return proxy_object.copy_host_object(proxy_object.*member);
        };

#ifdef WITH_ARA
        const auto resolve_proxy =
            [&](native_size_t id) -> std::shared_ptr<AraDocumentControllerProxy> {
            std::lock_guard lock(ara_document_controllers_mutex_);
            auto it = ara_document_controllers_.find(id);
            return it != ara_document_controllers_.end()
                       ? it->second
                       : nullptr;
        };
        const auto dispatch_model_update = [&](auto&& callback) -> Ack {
            if (auto result = maybe_run_on_mutual_recursion_thread(callback))
                return *result;
            logger_.log("WARNING: ARA model update arrived outside notifyModelUpdates");
            return callback();
        };
#endif
        const auto handlers =
            overload{
                [&](const Vst3ContextMenuProxy::Destruct& request)
                    -> Vst3ContextMenuProxy::Destruct::Response {
                    const auto& [proxy_object, _] =
                        get_proxy(request.owner_instance_id);

                    [[maybe_unused]] const bool unregistered =
                        proxy_object.unregister_context_menu(
                            request.context_menu_id);
                    assert(unregistered);

                    return Ack{};
                },
                [&](const WantsConfiguration& request)
                    -> WantsConfiguration::Response {
                    warn_on_version_mismatch(request.host_version);

                    return config_;
                },
                [&](const YaComponentHandler::BeginEdit& request)
                    -> YaComponentHandler::BeginEdit::Response {
                    const auto host_object_ptr =
                        host_object(request.owner_instance_id,
                                    &Vst3PluginProxyImpl::component_handler_);

                    return required_host_object(host_object_ptr).beginEdit(
                        request.id);
                },
                [&](const YaComponentHandler::PerformEdit& request)
                    -> YaComponentHandler::PerformEdit::Response {
                    const auto host_object_ptr =
                        host_object(request.owner_instance_id,
                                    &Vst3PluginProxyImpl::component_handler_);

                    return required_host_object(host_object_ptr).performEdit(
                        request.id, request.value_normalized);
                },
                [&](const YaComponentHandler::EndEdit& request)
                    -> YaComponentHandler::EndEdit::Response {
                    const auto host_object_ptr =
                        host_object(request.owner_instance_id,
                                    &Vst3PluginProxyImpl::component_handler_);

                    return required_host_object(host_object_ptr)
                        .endEdit(request.id);
                },
                [&](const YaComponentHandler::RestartComponent& request)
                    -> YaComponentHandler::RestartComponent::Response {
                    Steinberg::IPtr<Steinberg::Vst::IComponentHandler>
                        component_handler;
                    {
                        const auto& [proxy_object, _] =
                            get_proxy(request.owner_instance_id);

                        // To err on the safe side, we'll just always clear out
                        // all of our caches whenever a plugin requests a
                        // restart
                        proxy_object.clear_caches();
                        component_handler = proxy_object.copy_host_object(
                            proxy_object.component_handler_);
                    }

                    // The host may well reload the plugin or create another
                    // instance during this call, which needs the lock
                    return required_host_object(component_handler)
                        .restartComponent(request.flags);
                },
                [&](const YaComponentHandler2::SetDirty& request)
                    -> YaComponentHandler2::SetDirty::Response {
                    const auto host_object_ptr =
                        host_object(request.owner_instance_id,
                                    &Vst3PluginProxyImpl::component_handler_2_);

                    return required_host_object(host_object_ptr).setDirty(
                        request.state);
                },
                [&](const YaComponentHandler2::RequestOpenEditor& request)
                    -> YaComponentHandler2::RequestOpenEditor::Response {
                    const auto host_object_ptr =
                        host_object(request.owner_instance_id,
                                    &Vst3PluginProxyImpl::component_handler_2_);

                    return required_host_object(host_object_ptr)
                        .requestOpenEditor(request.name.c_str());
                },
                [&](const YaComponentHandler2::StartGroupEdit& request)
                    -> YaComponentHandler2::StartGroupEdit::Response {
                    const auto host_object_ptr =
                        host_object(request.owner_instance_id,
                                    &Vst3PluginProxyImpl::component_handler_2_);

                    return required_host_object(host_object_ptr)
                        .startGroupEdit();
                },
                [&](const YaComponentHandler2::FinishGroupEdit& request)
                    -> YaComponentHandler2::FinishGroupEdit::Response {
                    const auto host_object_ptr =
                        host_object(request.owner_instance_id,
                                    &Vst3PluginProxyImpl::component_handler_2_);

                    return required_host_object(host_object_ptr)
                        .finishGroupEdit();
                },
                [&](const YaComponentHandler3::CreateContextMenu& request)
                    -> YaComponentHandler3::CreateContextMenu::Response {
                    // XXX: As mentioned elsewhere, since VST3 only supports a
                    //      single plug view type at the moment we'll just
                    //      assume that this function is called from the last
                    //      (and only) `IPlugView*` instance returned by the
                    //      plugin.
                    // The host is called without the proxy map locked, see
                    // `host_object()`. The plugin asks for a menu from its
                    // editor, so the view outlives this call.
                    Vst3PlugViewProxyImpl* plug_view = nullptr;
                    Steinberg::IPtr<Steinberg::Vst::IComponentHandler3>
                        component_handler_3;
                    {
                        const auto& [proxy_object, _] =
                            get_proxy(request.owner_instance_id);
                        std::lock_guard view_lock(
                            proxy_object.plug_view_mutex_);
                        plug_view = proxy_object.last_created_plug_view_;
                        component_handler_3 = proxy_object.copy_host_object(
                            proxy_object.component_handler_3_);
                    }
                    if (!plug_view) {
                        return YaComponentHandler3::CreateContextMenuResponse{
                            .context_menu_args = std::nullopt};
                    }

                    Steinberg::IPtr<Steinberg::Vst::IContextMenu> context_menu =
                        Steinberg::owned(
                            required_host_object(component_handler_3)
                                .createContextMenu(plug_view,
                                                    request.param_id
                                                        ? &*request.param_id
                                                        : nullptr));

                    if (context_menu) {
                        const auto& [proxy_object, _] =
                            get_proxy(request.owner_instance_id);
                        const size_t context_menu_id =
                            proxy_object.register_context_menu(context_menu);

                        return YaComponentHandler3::CreateContextMenuResponse{
                            .context_menu_args =
                                Vst3ContextMenuProxy::ConstructArgs(
                                    context_menu, request.owner_instance_id,
                                    context_menu_id)};
                    } else {
                        return YaComponentHandler3::CreateContextMenuResponse{
                            .context_menu_args = std::nullopt};
                    }
                },
                [&](const YaComponentHandlerBusActivation::RequestBusActivation&
                        request) -> YaComponentHandlerBusActivation::
                                     RequestBusActivation::Response {
                                         const auto host_object_ptr = host_object(
                                             request.owner_instance_id,
                                             &Vst3PluginProxyImpl::
                                                 component_handler_bus_activation_);

                                         return required_host_object(
                                                    host_object_ptr)
                                             .requestBusActivation(
                                                 request.type, request.dir,
                                                 request.index, request.state);
                                     },
                [&](YaContextMenu::AddItem& request)
                    -> YaContextMenu::AddItem::Response {
                    // The menu and the target are looked up with the map
                    // locked and used without it, see `CreateContextMenu`
                    Steinberg::IPtr<Steinberg::Vst::IContextMenu> menu;
                    Steinberg::IPtr<YaContextMenuTarget> target;
                    {
                        const auto& [proxy_object, _] =
                            get_proxy(request.owner_instance_id);
                        std::lock_guard menus_lock(
                            proxy_object.context_menus_mutex_);
                        Vst3PluginProxyImpl::ContextMenu& context_menu =
                            proxy_object.context_menus_.at(
                                request.context_menu_id);

                        menu = context_menu.menu;
                        if (request.target) {
                            target =
                                Steinberg::owned(new YaContextMenuTargetImpl(
                                    *this, std::move(*request.target)));
                            context_menu.plugin_targets[request.item.tag] =
                                target;
                        }
                    }

                    return menu->addItem(request.item, target);
                },
                [&](const YaContextMenu::RemoveItem& request)
                    -> YaContextMenu::RemoveItem::Response {
                    Steinberg::IPtr<Steinberg::Vst::IContextMenu> menu;
                    Steinberg::IPtr<YaContextMenuTarget> target;
                    {
                        const auto& [proxy_object, _] =
                            get_proxy(request.owner_instance_id);
                        std::lock_guard menus_lock(
                            proxy_object.context_menus_mutex_);
                        Vst3PluginProxyImpl::ContextMenu& context_menu =
                            proxy_object.context_menus_.at(
                                request.context_menu_id);

                        menu = context_menu.menu;
                        if (const auto it = context_menu.plugin_targets.find(
                                request.item.tag);
                            it != context_menu.plugin_targets.end()) {
                            target = it->second;
                        }
                    }

                    return menu->removeItem(request.item, target);
                },
                [&](const YaContextMenu::Popup& request)
                    -> YaContextMenu::Popup::Response {
                    // REAPER requires this to be run from its provided event
                    // loop or else it will likely segfault at some point. The
                    // task is queued while the locks keep the plugin proxy and
                    // the view alive, and the wait happens without them:
                    // creating or destroying another object of this plugin
                    // needs exclusive access on the host's GUI thread, and
                    // both threads would then wait for each other forever. The
                    // task holds its own reference to the menu.
                    Vst3PlugViewProxyImpl* plug_view = nullptr;
                    Steinberg::IPtr<Steinberg::Vst::IContextMenu> menu;
                    std::optional<std::future<tresult>> scheduled;
                    {
                        const auto& [proxy_object, _] =
                            get_proxy(request.owner_instance_id);
                        {
                            std::lock_guard menus_lock(
                                proxy_object.context_menus_mutex_);
                            menu = proxy_object.context_menus_
                                       .at(request.context_menu_id)
                                       .menu;
                        }

                        std::lock_guard view_lock(
                            proxy_object.plug_view_mutex_);
                        plug_view = proxy_object.last_created_plug_view_;
                        if (!plug_view) {
                            return Steinberg::kResultFalse;
                        }

                        scheduled = plug_view->try_schedule_gui_task(
                            [menu, x = request.x, y = request.y]() -> tresult {
                                return menu->popup(x, y);
                            });
                    }
                    if (scheduled) {
                        return scheduled->get();
                    }

                    // A host without `IRunLoop`
                    return plug_view->run_gui_task([&]() -> tresult {
                        return menu->popup(request.x, request.y);
                    });
                },
                [&](YaContextMenuTarget::ExecuteMenuItem& request)
                    -> YaContextMenuTarget::ExecuteMenuItem::Response {
                    // This is of course only used for calling host defined
                    // targets from the plugin, this will never be called when
                    // the plugin calls their own targets for whatever reason
                    Steinberg::IPtr<Steinberg::Vst::IContextMenu> menu;
                    {
                        const auto& [proxy, _] =
                            get_proxy(request.owner_instance_id);
                        std::lock_guard menus_lock(proxy.context_menus_mutex_);
                        menu = proxy.context_menus_.at(request.context_menu_id)
                                   .menu;
                    }

                    Steinberg::Vst::IContextMenuItem item;
                    Steinberg::Vst::IContextMenuTarget* target = nullptr;
                    if (menu->getItem(request.item_id, item, &target) ==
                            Steinberg::kResultOk &&
                        target) {
                        return target->executeMenuItem(request.tag);
                    } else {
                        logger_.log(
                            "WARNING: A IContextMenuTarget::ExecuteMenuItem "
                            "from the plugin could not be handled");

                        return Steinberg::kInvalidArgument;
                    }
                },
                [&](YaConnectionPoint::Notify& request)
                    -> YaConnectionPoint::Notify::Response {
                    const auto connection_point_proxy = host_object(
                        request.instance_id,
                        &Vst3PluginProxyImpl::connection_point_proxy_);

                    return required_host_object(connection_point_proxy)
                        .notify(&request.message_ptr);
                },
                [&](const YaHostApplication::GetName& request)
                    -> YaHostApplication::GetName::Response {
                    tresult result;
                    Steinberg::Vst::String128 name{0};

                    // HACK: Certain plugins may have undesirable DAW-specific
                    //       behaviour. Chromaphone 3 for instance has broken
                    //       text input dialogs when using Bitwig. We can work
                    //       around these issues by reporting we're running
                    //       under some other host. We do this here to stay
                    //       consistent with the VST2 version, where it has to
                    //       be done on the plugin's side.
                    if (config_.hide_daw) {
                        // This is the only sane-ish way to copy a c-style
                        // string to an UTF-16 string buffer
                        Steinberg::UString128(product_name_override)
                            .copyTo(name, 128);

                        result = Steinberg::kResultOk;
                    } else {
                        // There can be a global host context in addition to
                        // plugin-specific host contexts, so we need to call the
                        // function on correct context
                        if (request.owner_instance_id) {
                            const auto host_application = host_object(
                                *request.owner_instance_id,
                                &Vst3PluginProxyImpl::host_application_);

                            result = required_host_object(host_application)
                                         .getName(name);
                        } else {
                            result =
                                plugin_factory_->host_application_->getName(
                                    name);
                        }
                    }

                    return YaHostApplication::GetNameResponse{
                        .result = result,
                        .name = string128_to_u16string(name),
                    };
                },
                [&](YaPlugFrame::ResizeView& request)
                    -> YaPlugFrame::ResizeView::Response {
                    // REAPER requires this to be run from its provided event
                    // loop or else it will likely segfault at some point. As
                    // with `Popup`, the task is queued while the locks keep
                    // the view alive, and the wait happens without them.
                    // XXX: As mentioned elsewhere, since VST3 only supports a
                    //      single plug view type at the moment we'll just
                    //      assume that this function is called from the last
                    //      (and only) `IPlugView*` instance returned by the
                    //      plugin.
                    auto resize = [new_size = request.new_size](
                                            Vst3PlugViewProxyImpl* view) mutable
                        -> tresult {
                        return required_host_object(view->plug_frame_)
                            .resizeView(view, &new_size);
                    };

                    Vst3PlugViewProxyImpl* plug_view = nullptr;
                    std::optional<std::future<tresult>> scheduled;
                    {
                        const auto& [proxy_object, _] =
                            get_proxy(request.owner_instance_id);
                        std::lock_guard view_lock(
                            proxy_object.plug_view_mutex_);
                        plug_view = proxy_object.last_created_plug_view_;
                        if (!plug_view) {
                            return Steinberg::kResultFalse;
                        }

                        scheduled = plug_view->try_schedule_gui_task(
                            [resize, plug_view]() mutable -> tresult {
                                return resize(plug_view);
                            });
                    }
                    if (scheduled) {
                        return scheduled->get();
                    }

                    // A host without `IRunLoop`
                    return plug_view->run_gui_task(
                        [&]() -> tresult { return resize(plug_view); });
                },
                [&](const YaPlugInterfaceSupport::IsPlugInterfaceSupported&
                        request)
                    -> YaPlugInterfaceSupport::IsPlugInterfaceSupported::
                        Response {
                            // TODO: For correctness' sake we should
                            //       automatically reject queries for interfaces
                            //       we don't yet or can't implement, like the
                            //       ARA interfaces.
                            if (request.owner_instance_id) {
                                const auto plug_interface_support = host_object(
                                    *request.owner_instance_id,
                                    &Vst3PluginProxyImpl::
                                        plug_interface_support_);

                                return required_host_object(
                                           plug_interface_support)
                                    .isPlugInterfaceSupported(
                                        request.iid.get_native_uid().data());
                            } else {
                                return plugin_factory_->plug_interface_support_
                                    ->isPlugInterfaceSupported(
                                        request.iid.get_native_uid().data());
                            }
                        },
                [&](const YaProgress::Start& request)
                    -> YaProgress::Start::Response {
                    const auto host_object_ptr =
                        host_object(request.owner_instance_id,
                                    &Vst3PluginProxyImpl::progress_);

                    Steinberg::Vst::IProgress::ID out_id;
                    const tresult result =
                        required_host_object(host_object_ptr)
                            .start(request.type,
                                   request.optional_description
                                       ? u16string_to_tchar_pointer(
                                             *request.optional_description)
                                       : nullptr,
                                   out_id);

                    return YaProgress::StartResponse{.result = result,
                                                     .out_id = out_id};
                },
                [&](const YaProgress::Update& request)
                    -> YaProgress::Update::Response {
                    const auto host_object_ptr =
                        host_object(request.owner_instance_id,
                                    &Vst3PluginProxyImpl::progress_);

                    return required_host_object(host_object_ptr)
                        .update(request.id, request.norm_value);
                },
                [&](const YaProgress::Finish& request)
                    -> YaProgress::Finish::Response {
                    const auto host_object_ptr =
                        host_object(request.owner_instance_id,
                                    &Vst3PluginProxyImpl::progress_);

                    return required_host_object(host_object_ptr)
                        .finish(request.id);
                },
                [&](const YaUnitHandler::NotifyUnitSelection& request)
                    -> YaUnitHandler::NotifyUnitSelection::Response {
                    const auto host_object_ptr =
                        host_object(request.owner_instance_id,
                                    &Vst3PluginProxyImpl::unit_handler_);

                    return required_host_object(host_object_ptr)
                        .notifyUnitSelection(request.unit_id);
                },
                [&](const YaUnitHandler::NotifyProgramListChange& request)
                    -> YaUnitHandler::NotifyProgramListChange::Response {
                    const auto host_object_ptr =
                        host_object(request.owner_instance_id,
                                    &Vst3PluginProxyImpl::unit_handler_);

                    return required_host_object(host_object_ptr)
                        .notifyProgramListChange(request.list_id,
                                                 request.program_index);
                },
                [&](const YaUnitHandler2::NotifyUnitByBusChange& request)
                    -> YaUnitHandler2::NotifyUnitByBusChange::Response {
                    const auto host_object_ptr =
                        host_object(request.owner_instance_id,
                                    &Vst3PluginProxyImpl::unit_handler_2_);

                    return required_host_object(host_object_ptr)
                        .notifyUnitByBusChange();
                },
#ifdef WITH_ARA
                [&](const YaAra::HostCallback::GetArchiveSize& request)
                    -> YaAra::HostCallback::GetArchiveSize::Response {
                    auto proxy = resolve_proxy(request.ara_dc_id);
                    if (!proxy)
                        return {0};
                    if (!proxy->host_instance_ ||
                        !proxy->host_instance_->archivingControllerInterface)
                        return {0};
                    auto reader = reinterpret_cast<ARA::ARAArchiveReaderHostRef>(
                        request.archive_reader_host_ref);
                    const ARA::ARASize size =
                        proxy->host_instance_->archivingControllerInterface
                            ->getArchiveSize(
                                proxy->host_instance_->archivingControllerHostRef,
                                reader);
                    return {static_cast<uint64_t>(size)};
                },
                [&](const YaAra::HostCallback::ReadBytesFromArchive& request)
                    -> YaAra::HostCallback::ReadBytesFromArchive::Response {
                    auto proxy = resolve_proxy(request.ara_dc_id);
                    if (!proxy)
                        return {{}};
                    constexpr uint64_t kMaxAraArchiveReadBytes = 64u * 1024u * 1024u;
                    if (request.length > kMaxAraArchiveReadBytes)
                        return {{}};
                    if (!proxy->host_instance_ ||
                        !proxy->host_instance_->archivingControllerInterface)
                        return {{}};
                    auto reader = reinterpret_cast<ARA::ARAArchiveReaderHostRef>(
                        request.archive_reader_host_ref);
                    std::vector<uint8_t> buf(request.length);
                    const ARA::ARABool ok =
                        proxy->host_instance_->archivingControllerInterface
                            ->readBytesFromArchive(
                                proxy->host_instance_->archivingControllerHostRef,
                                reader,
                                static_cast<ARA::ARASize>(request.position),
                                static_cast<ARA::ARASize>(request.length),
                                buf.data());
                    if (!ok)
                        buf.clear();
                    return {std::move(buf)};
                },
                [&](const YaAra::HostCallback::WriteBytesToArchive& request)
                    -> YaAra::HostCallback::WriteBytesToArchive::Response {
                    auto proxy = resolve_proxy(request.ara_dc_id);
                    if (!proxy)
                        return {0};
                    if (!proxy->host_instance_ ||
                        !proxy->host_instance_->archivingControllerInterface)
                        return {0};
                    auto writer = reinterpret_cast<ARA::ARAArchiveWriterHostRef>(
                        request.archive_writer_host_ref);
                    const ARA::ARABool ok =
                        proxy->host_instance_->archivingControllerInterface
                            ->writeBytesToArchive(
                                proxy->host_instance_->archivingControllerHostRef,
                                writer,
                                static_cast<ARA::ARASize>(request.position),
                                static_cast<ARA::ARASize>(request.data.size()),
                                request.data.data());
                    return {ok ? 1 : 0};
                },
                [&](const YaAra::HostCallback::NotifyDocumentArchivingProgress&
                        request)
                    -> YaAra::HostCallback::NotifyDocumentArchivingProgress::
                        Response {
                    auto proxy = resolve_proxy(request.ara_dc_id);
                    if (!proxy)
                        return Ack{};
                    if (proxy->host_instance_ &&
                        proxy->host_instance_->archivingControllerInterface)
                        proxy->host_instance_->archivingControllerInterface
                            ->notifyDocumentArchivingProgress(
                                proxy->host_instance_->archivingControllerHostRef,
                                request.value);
                    return Ack{};
                },
                [&](const YaAra::HostCallback::NotifyDocumentUnarchivingProgress&
                        request)
                    -> YaAra::HostCallback::NotifyDocumentUnarchivingProgress::
                        Response {
                    auto proxy = resolve_proxy(request.ara_dc_id);
                    if (!proxy)
                        return Ack{};
                    if (proxy->host_instance_ &&
                        proxy->host_instance_->archivingControllerInterface)
                        proxy->host_instance_->archivingControllerInterface
                            ->notifyDocumentUnarchivingProgress(
                                proxy->host_instance_->archivingControllerHostRef,
                                request.value);
                    return Ack{};
                },
                [&](const YaAra::HostCallback::GetDocumentArchiveID& request)
                    -> YaAra::HostCallback::GetDocumentArchiveID::Response {
                    auto proxy = resolve_proxy(request.ara_dc_id);
                    if (!proxy)
                        return {{}};
                    if (!proxy->host_instance_ ||
                        !proxy->host_instance_->archivingControllerInterface)
                        return {{}};
                    auto reader = reinterpret_cast<ARA::ARAArchiveReaderHostRef>(
                        request.archive_reader_host_ref);
                    ARA::ARAPersistentID id =
                        proxy->host_instance_->archivingControllerInterface
                            ->getDocumentArchiveID(
                                proxy->host_instance_->archivingControllerHostRef,
                                reader);
                    return {id ? std::string(id) : std::string{}};
                },
                [&](const YaAra::HostCallback::IsMusicalContextContentAvailable&
                        request)
                    -> YaAra::HostCallback::IsMusicalContextContentAvailable::
                        Response {
                    auto proxy = resolve_proxy(request.ara_dc_id);
                    if (!proxy)
                        return {0};
                    if (!proxy->host_instance_ ||
                        !proxy->host_instance_->contentAccessControllerInterface)
                        return {0};
                    ARA::ARAMusicalContextHostRef ctx{};
                    {
                        std::lock_guard ref_lock(proxy->host_refs_mutex_);
                        auto ctx_it = proxy->musical_context_host_refs_.find(
                            request.musical_context_host_ref);
                        if (ctx_it == proxy->musical_context_host_refs_.end())
                            return {0};
                        ctx = ctx_it->second;
                    }
                    return {static_cast<int32_t>(
                        proxy->host_instance_->contentAccessControllerInterface
                            ->isMusicalContextContentAvailable(
                                proxy->host_instance_
                                    ->contentAccessControllerHostRef,
                                ctx,
                                static_cast<ARA::ARAContentType>(
                                    request.content_type)))};
                },
                [&](const YaAra::HostCallback::GetMusicalContextContentGrade&
                        request)
                    -> YaAra::HostCallback::GetMusicalContextContentGrade::
                        Response {
                    auto proxy = resolve_proxy(request.ara_dc_id);
                    if (!proxy)
                        return {0};
                    if (!proxy->host_instance_ ||
                        !proxy->host_instance_->contentAccessControllerInterface)
                        return {0};
                    ARA::ARAMusicalContextHostRef ctx{};
                    {
                        std::lock_guard ref_lock(proxy->host_refs_mutex_);
                        auto ctx_it = proxy->musical_context_host_refs_.find(
                            request.musical_context_host_ref);
                        if (ctx_it == proxy->musical_context_host_refs_.end())
                            return {0};
                        ctx = ctx_it->second;
                    }
                    return {static_cast<int32_t>(
                        proxy->host_instance_->contentAccessControllerInterface
                            ->getMusicalContextContentGrade(
                                proxy->host_instance_
                                    ->contentAccessControllerHostRef,
                                ctx,
                                static_cast<ARA::ARAContentType>(
                                    request.content_type)))};
                },
                [&](const YaAra::HostCallback::CreateMusicalContextContentReader&
                        request)
                    -> YaAra::HostCallback::CreateMusicalContextContentReader::
                        Response {
                    auto proxy = resolve_proxy(request.ara_dc_id);
                    if (!proxy)
                        return {};
                    if (!proxy->host_instance_ ||
                        !proxy->host_instance_->contentAccessControllerInterface)
                        return {};
                    ARA::ARAMusicalContextHostRef ctx{};
                    {
                        std::lock_guard ref_lock(proxy->host_refs_mutex_);
                        auto ctx_it = proxy->musical_context_host_refs_.find(
                            request.musical_context_host_ref);
                        if (ctx_it == proxy->musical_context_host_refs_.end())
                            return {};
                        ctx = ctx_it->second;
                    }
                    ARA::ARAContentTimeRange ara_range{};
                    const ARA::ARAContentTimeRange* range_ptr = nullptr;
                    if (request.range) {
                        ara_range = {request.range->start,
                                     request.range->duration};
                        range_ptr = &ara_range;
                    }
                    ARA::ARAContentReaderHostRef reader =
                        proxy->host_instance_->contentAccessControllerInterface
                            ->createMusicalContextContentReader(
                                proxy->host_instance_
                                    ->contentAccessControllerHostRef,
                                ctx,
                                static_cast<ARA::ARAContentType>(
                                    request.content_type),
                                range_ptr);
                    if (!reader) {
                        return {};
                    }
                    // The plugin will read all events right away, so they go along
                    YaAra::ContentReaderResponse response{};
                    response.reader_ref =
                        proxy->next_content_reader_handle_.fetch_add(1);
                    const auto* content_access =
                        proxy->host_instance_->contentAccessControllerInterface;
                    const auto content_access_ref =
                        proxy->host_instance_->contentAccessControllerHostRef;
                    YaAra::prefetch_content_events(
                        response,
                        static_cast<ARA::ARAContentType>(request.content_type),
                        content_access->getContentReaderEventCount(content_access_ref,
                                                                   reader),
                        [&](int32_t index) {
                            return content_access->getContentReaderDataForEvent(
                                content_access_ref, reader, index);
                        });
                    {
                        std::lock_guard ref_lock(proxy->host_refs_mutex_);
                        proxy->content_reader_host_refs_.emplace(response.reader_ref,
                                                                 reader);
                    }
                    return response;
                },
                [&](const YaAra::HostCallback::IsAudioSourceContentAvailable&
                        request)
                    -> YaAra::HostCallback::IsAudioSourceContentAvailable::
                        Response {
                    auto proxy = resolve_proxy(request.ara_dc_id);
                    if (!proxy)
                        return {0};
                    if (!proxy->host_instance_ ||
                        !proxy->host_instance_->contentAccessControllerInterface)
                        return {0};
                    ARA::ARAAudioSourceHostRef src{};
                    {
                        std::lock_guard ref_lock(proxy->host_refs_mutex_);
                        auto src_it = proxy->audio_source_host_refs_.find(
                            request.audio_source_host_ref);
                        if (src_it == proxy->audio_source_host_refs_.end())
                            return {0};
                        src = src_it->second;
                    }
                    return {static_cast<int32_t>(
                        proxy->host_instance_->contentAccessControllerInterface
                            ->isAudioSourceContentAvailable(
                                proxy->host_instance_
                                    ->contentAccessControllerHostRef,
                                src,
                                static_cast<ARA::ARAContentType>(
                                    request.content_type)))};
                },
                [&](const YaAra::HostCallback::GetAudioSourceContentGrade&
                        request)
                    -> YaAra::HostCallback::GetAudioSourceContentGrade::
                        Response {
                    auto proxy = resolve_proxy(request.ara_dc_id);
                    if (!proxy)
                        return {0};
                    if (!proxy->host_instance_ ||
                        !proxy->host_instance_->contentAccessControllerInterface)
                        return {0};
                    ARA::ARAAudioSourceHostRef src{};
                    {
                        std::lock_guard ref_lock(proxy->host_refs_mutex_);
                        auto src_it = proxy->audio_source_host_refs_.find(
                            request.audio_source_host_ref);
                        if (src_it == proxy->audio_source_host_refs_.end())
                            return {0};
                        src = src_it->second;
                    }
                    return {static_cast<int32_t>(
                        proxy->host_instance_->contentAccessControllerInterface
                            ->getAudioSourceContentGrade(
                                proxy->host_instance_
                                    ->contentAccessControllerHostRef,
                                src,
                                static_cast<ARA::ARAContentType>(
                                    request.content_type)))};
                },
                [&](const YaAra::HostCallback::CreateAudioSourceContentReader&
                        request)
                    -> YaAra::HostCallback::CreateAudioSourceContentReader::
                        Response {
                    auto proxy = resolve_proxy(request.ara_dc_id);
                    if (!proxy)
                        return {};
                    if (!proxy->host_instance_ ||
                        !proxy->host_instance_->contentAccessControllerInterface)
                        return {};
                    ARA::ARAAudioSourceHostRef src_ref{};
                    {
                        std::lock_guard ref_lock(proxy->host_refs_mutex_);
                        auto src_it = proxy->audio_source_host_refs_.find(
                            request.audio_source_host_ref);
                        if (src_it == proxy->audio_source_host_refs_.end())
                            return {};
                        src_ref = src_it->second;
                    }
                    ARA::ARAContentTimeRange ara_range{};
                    const ARA::ARAContentTimeRange* range_ptr = nullptr;
                    if (request.range) {
                        ara_range = {request.range->start,
                                     request.range->duration};
                        range_ptr = &ara_range;
                    }
                    ARA::ARAContentReaderHostRef reader =
                        proxy->host_instance_->contentAccessControllerInterface
                            ->createAudioSourceContentReader(
                                proxy->host_instance_
                                    ->contentAccessControllerHostRef,
                                src_ref,
                                static_cast<ARA::ARAContentType>(
                                    request.content_type),
                                range_ptr);
                    if (!reader) {
                        return {};
                    }
                    // The plugin will read all events right away, so they go along
                    YaAra::ContentReaderResponse response{};
                    response.reader_ref =
                        proxy->next_content_reader_handle_.fetch_add(1);
                    const auto* content_access =
                        proxy->host_instance_->contentAccessControllerInterface;
                    const auto content_access_ref =
                        proxy->host_instance_->contentAccessControllerHostRef;
                    YaAra::prefetch_content_events(
                        response,
                        static_cast<ARA::ARAContentType>(request.content_type),
                        content_access->getContentReaderEventCount(content_access_ref,
                                                                   reader),
                        [&](int32_t index) {
                            return content_access->getContentReaderDataForEvent(
                                content_access_ref, reader, index);
                        });
                    {
                        std::lock_guard ref_lock(proxy->host_refs_mutex_);
                        proxy->content_reader_host_refs_.emplace(response.reader_ref,
                                                                 reader);
                    }
                    return response;
                },
                [&](const YaAra::HostCallback::GetContentReaderEventCount&
                        request)
                    -> YaAra::HostCallback::GetContentReaderEventCount::
                        Response {
                    auto proxy = resolve_proxy(request.ara_dc_id);
                    if (!proxy || !proxy->host_instance_ ||
                        !proxy->host_instance_->contentAccessControllerInterface)
                        return {0};
                    ARA::ARAContentReaderHostRef reader = nullptr;
                    {
                        std::lock_guard ref_lock(proxy->host_refs_mutex_);
                        auto r_it = proxy->content_reader_host_refs_.find(
                            request.content_reader_host_ref);
                        if (r_it == proxy->content_reader_host_refs_.end())
                            return {0};
                        reader = r_it->second;
                    }
                    return {proxy->host_instance_
                                ->contentAccessControllerInterface
                                ->getContentReaderEventCount(
                                    proxy->host_instance_
                                        ->contentAccessControllerHostRef,
                                    reader)};
                },
                [&](const YaAra::HostCallback::GetContentReaderDataForEvent&
                        request)
                    -> YaAra::HostCallback::GetContentReaderDataForEvent::
                        Response {
                    auto proxy = resolve_proxy(request.ara_dc_id);
                    if (!proxy || !proxy->host_instance_ ||
                        !proxy->host_instance_->contentAccessControllerInterface)
                        return {{}};
                    ARA::ARAContentReaderHostRef reader = nullptr;
                    {
                        std::lock_guard ref_lock(proxy->host_refs_mutex_);
                        auto r_it = proxy->content_reader_host_refs_.find(
                            request.content_reader_host_ref);
                        if (r_it == proxy->content_reader_host_refs_.end())
                            return {{}};
                        reader = r_it->second;
                    }
                    const void* data =
                        proxy->host_instance_->contentAccessControllerInterface
                            ->getContentReaderDataForEvent(
                                proxy->host_instance_
                                    ->contentAccessControllerHostRef,
                                reader, request.event_index);
                    return {encode_ara_content_event(
                        static_cast<ARA::ARAContentType>(request.content_type),
                        data)};
                },
                [&](const YaAra::HostCallback::DestroyContentReader& request)
                    -> YaAra::HostCallback::DestroyContentReader::Response {
                    auto proxy = resolve_proxy(request.ara_dc_id);
                    if (!proxy)
                        return Ack{};
                    ARA::ARAContentReaderHostRef reader = nullptr;
                    {
                        std::lock_guard ref_lock(proxy->host_refs_mutex_);
                        auto it = proxy->content_reader_host_refs_.find(
                            request.content_reader_host_ref);
                        if (it == proxy->content_reader_host_refs_.end())
                            return Ack{};
                        reader = it->second;
                        proxy->content_reader_host_refs_.erase(it);
                    }
                    if (proxy->host_instance_ &&
                        proxy->host_instance_->contentAccessControllerInterface) {
                        proxy->host_instance_->contentAccessControllerInterface
                            ->destroyContentReader(
                                proxy->host_instance_
                                    ->contentAccessControllerHostRef,
                                reader);
                    }
                    return Ack{};
                },
                [&](const YaAra::HostCallback::NotifyAudioSourceAnalysisProgress&
                        request)
                    -> YaAra::HostCallback::NotifyAudioSourceAnalysisProgress::
                        Response {
                    return dispatch_model_update([&]() -> Ack {
                        auto proxy = resolve_proxy(request.ara_dc_id);
                        if (!proxy || !proxy->host_instance_ ||
                            !proxy->host_instance_->modelUpdateControllerInterface)
                            return Ack{};
                        ARA::ARAAudioSourceHostRef source{};
                        {
                            std::lock_guard lock(proxy->host_refs_mutex_);
                            auto it = proxy->audio_source_host_refs_.find(
                                request.audio_source_host_ref);
                            if (it == proxy->audio_source_host_refs_.end())
                                return Ack{};
                            source = it->second;
                        }
                        proxy->host_instance_->modelUpdateControllerInterface
                            ->notifyAudioSourceAnalysisProgress(
                                proxy->host_instance_->modelUpdateControllerHostRef,
                                source,
                                static_cast<ARA::ARAAnalysisProgressState>(
                                    request.state), request.value);
                        return Ack{};
                    });
                },
                [&](const YaAra::HostCallback::NotifyAudioSourceContentChanged&
                        request)
                    -> YaAra::HostCallback::NotifyAudioSourceContentChanged::
                        Response {
                    return dispatch_model_update([&]() -> Ack {
                        auto proxy = resolve_proxy(request.ara_dc_id);
                        if (!proxy || !proxy->host_instance_ ||
                            !proxy->host_instance_->modelUpdateControllerInterface)
                            return Ack{};
                        ARA::ARAAudioSourceHostRef source{};
                        {
                            std::lock_guard lock(proxy->host_refs_mutex_);
                            auto it = proxy->audio_source_host_refs_.find(
                                request.audio_source_host_ref);
                            if (it == proxy->audio_source_host_refs_.end())
                                return Ack{};
                            source = it->second;
                        }
                        ARA::ARAContentTimeRange ara_range{};
                        const ARA::ARAContentTimeRange* range_ptr = nullptr;
                        if (request.range) {
                            ara_range = {request.range->start, request.range->duration};
                            range_ptr = &ara_range;
                        }
                        proxy->host_instance_->modelUpdateControllerInterface
                            ->notifyAudioSourceContentChanged(
                                proxy->host_instance_->modelUpdateControllerHostRef,
                                source, range_ptr,
                                static_cast<ARA::ARAContentUpdateFlags>(request.flags));
                        return Ack{};
                    });
                },
                [&](const YaAra::HostCallback::
                        NotifyAudioModificationContentChanged& request)
                    -> YaAra::HostCallback::
                        NotifyAudioModificationContentChanged::Response {
                    return dispatch_model_update([&]() -> Ack {
                        auto proxy = resolve_proxy(request.ara_dc_id);
                        if (!proxy || !proxy->host_instance_ ||
                            !proxy->host_instance_->modelUpdateControllerInterface)
                            return Ack{};
                        ARA::ARAAudioModificationHostRef modification{};
                        {
                            std::lock_guard lock(proxy->host_refs_mutex_);
                            auto it = proxy->audio_modification_host_refs_.find(
                                request.audio_modification_host_ref);
                            if (it == proxy->audio_modification_host_refs_.end())
                                return Ack{};
                            modification = it->second;
                        }
                        ARA::ARAContentTimeRange ara_range{};
                        const ARA::ARAContentTimeRange* range_ptr = nullptr;
                        if (request.range) {
                            ara_range = {request.range->start, request.range->duration};
                            range_ptr = &ara_range;
                        }
                        proxy->host_instance_->modelUpdateControllerInterface
                            ->notifyAudioModificationContentChanged(
                                proxy->host_instance_->modelUpdateControllerHostRef,
                                modification, range_ptr,
                                static_cast<ARA::ARAContentUpdateFlags>(request.flags));
                        return Ack{};
                    });
                },
                [&](const YaAra::HostCallback::
                        NotifyPlaybackRegionContentChanged& request)
                    -> YaAra::HostCallback::
                        NotifyPlaybackRegionContentChanged::Response {
                    return dispatch_model_update([&]() -> Ack {
                        auto proxy = resolve_proxy(request.ara_dc_id);
                        if (!proxy || !proxy->host_instance_ ||
                            !proxy->host_instance_->modelUpdateControllerInterface)
                            return Ack{};
                        ARA::ARAPlaybackRegionHostRef region{};
                        {
                            std::lock_guard lock(proxy->host_refs_mutex_);
                            auto it = proxy->playback_region_host_refs_.find(
                                request.playback_region_host_ref);
                            if (it == proxy->playback_region_host_refs_.end())
                                return Ack{};
                            region = it->second;
                        }
                        ARA::ARAContentTimeRange ara_range{};
                        const ARA::ARAContentTimeRange* range_ptr = nullptr;
                        if (request.range) {
                            ara_range = {request.range->start, request.range->duration};
                            range_ptr = &ara_range;
                        }
                        proxy->host_instance_->modelUpdateControllerInterface
                            ->notifyPlaybackRegionContentChanged(
                                proxy->host_instance_->modelUpdateControllerHostRef,
                                region, range_ptr,
                                static_cast<ARA::ARAContentUpdateFlags>(request.flags));
                        return Ack{};
                    });
                },
                [&](const YaAra::HostCallback::NotifyDocumentDataChanged& request)
                    -> YaAra::HostCallback::NotifyDocumentDataChanged::Response {
                    return dispatch_model_update([&]() -> Ack {
                        auto proxy = resolve_proxy(request.ara_dc_id);
                        if (!proxy)
                            return Ack{};
                        const auto* iface = proxy->host_instance_
                                                ? proxy->host_instance_->modelUpdateControllerInterface
                                                : nullptr;
                        if (iface && iface->structSize >=
                                         ARA_IMPLEMENTED_STRUCT_SIZE(
                                             ARAModelUpdateControllerInterface,
                                             notifyDocumentDataChanged) &&
                            iface->notifyDocumentDataChanged)
                            iface->notifyDocumentDataChanged(
                                proxy->host_instance_->modelUpdateControllerHostRef);
                        return Ack{};
                    });
                },
                [&](const YaAra::HostCallback::RequestStartPlayback& request)
                    -> YaAra::HostCallback::RequestStartPlayback::Response {
                    auto proxy = resolve_proxy(request.ara_dc_id);
                    if (!proxy)
                        return Ack{};
                    if (proxy->host_instance_ &&
                        proxy->host_instance_->playbackControllerInterface)
                        proxy->host_instance_->playbackControllerInterface
                            ->requestStartPlayback(
                                proxy->host_instance_->playbackControllerHostRef);
                    return Ack{};
                },
                [&](const YaAra::HostCallback::RequestStopPlayback& request)
                    -> YaAra::HostCallback::RequestStopPlayback::Response {
                    auto proxy = resolve_proxy(request.ara_dc_id);
                    if (!proxy)
                        return Ack{};
                    if (proxy->host_instance_ &&
                        proxy->host_instance_->playbackControllerInterface)
                        proxy->host_instance_->playbackControllerInterface
                            ->requestStopPlayback(
                                proxy->host_instance_->playbackControllerHostRef);
                    return Ack{};
                },
                [&](const YaAra::HostCallback::RequestSetPlaybackPosition&
                        request)
                    -> YaAra::HostCallback::RequestSetPlaybackPosition::
                        Response {
                    auto proxy = resolve_proxy(request.ara_dc_id);
                    if (!proxy)
                        return Ack{};
                    if (proxy->host_instance_ &&
                        proxy->host_instance_->playbackControllerInterface)
                        proxy->host_instance_->playbackControllerInterface
                            ->requestSetPlaybackPosition(
                                proxy->host_instance_->playbackControllerHostRef,
                                request.time_position);
                    return Ack{};
                },
                [&](const YaAra::HostCallback::RequestSetCycleRange& request)
                    -> YaAra::HostCallback::RequestSetCycleRange::Response {
                    auto proxy = resolve_proxy(request.ara_dc_id);
                    if (!proxy)
                        return Ack{};
                    if (proxy->host_instance_ &&
                        proxy->host_instance_->playbackControllerInterface)
                        proxy->host_instance_->playbackControllerInterface
                            ->requestSetCycleRange(
                            proxy->host_instance_->playbackControllerHostRef,
                            request.start_time,
                            request.duration);
                    return Ack{};
                },
                [&](const YaAra::HostCallback::RequestEnableCycle& request)
                    -> YaAra::HostCallback::RequestEnableCycle::Response {
                    auto proxy = resolve_proxy(request.ara_dc_id);
                    if (!proxy)
                        return Ack{};
                    if (proxy->host_instance_ &&
                        proxy->host_instance_->playbackControllerInterface)
                        proxy->host_instance_->playbackControllerInterface
                            ->requestEnableCycle(
                                proxy->host_instance_->playbackControllerHostRef,
                                static_cast<ARA::ARABool>(request.enable));
                    return Ack{};
                },
                [&](const YaAra::CreateAudioReader& request)
                    -> YaAra::CreateAudioReader::Response {
                    auto proxy = resolve_proxy(request.ara_dc_id);
                    if (!proxy || !proxy->host_instance_ ||
                        !proxy->host_instance_->audioAccessControllerInterface)
                        return {};
                    ARA::ARAAudioSourceHostRef host_ref = nullptr;
                    int32_t channel_count = 0;
                    {
                        std::lock_guard ref_lock(proxy->host_refs_mutex_);
                        auto src_it = proxy->audio_source_host_refs_.find(
                            request.audio_source_host_ref);
                        if (src_it == proxy->audio_source_host_refs_.end())
                            return {};
                        host_ref = src_it->second;
                        auto cc_it = proxy->audio_source_channel_counts_.find(
                            request.audio_source_host_ref);
                        channel_count =
                            cc_it != proxy->audio_source_channel_counts_.end()
                                ? cc_it->second
                                : 0;
                    }
                    if (channel_count <= 0 || channel_count > 8191)
                        return {};
                    const uint32_t bytes_per_sample =
                        static_cast<uint32_t>(request.use_64bit ? sizeof(double)
                                                                 : sizeof(float));
                    const uint32_t max_block =
                        static_cast<uint32_t>(65536) * bytes_per_sample;
                    if (static_cast<uint64_t>(channel_count) * max_block >
                        std::numeric_limits<uint32_t>::max())
                        return {};
                    ARA::ARAAudioReaderHostRef reader =
                        proxy->host_instance_->audioAccessControllerInterface
                            ->createAudioReaderForSource(
                                proxy->host_instance_->audioAccessControllerHostRef,
                                host_ref,
                                static_cast<ARA::ARABool>(request.use_64bit));
                    if (!reader) {
                        logger_.log(
                            "WARNING: ARA createAudioReaderForSource returned "
                            "null for src=" +
                            std::to_string(request.audio_source_host_ref));
                        return {};
                    }
                    const uint64_t reader_id =
                        proxy->next_audio_reader_handle_.fetch_add(1);
                    {
                        std::lock_guard ref_lock(proxy->host_refs_mutex_);
                        proxy->audio_reader_host_refs_.emplace(reader_id, reader);
                    }
                    AudioShmBuffer::Config cfg{};
                    // The name has to be unique on the whole system. Reader IDs
                    // start at 1 for every document controller, so on their
                    // own two ARA plugins, or two hosts, would map the same
                    // memory and read each other's audio.
                    cfg.name = sockets_.base_dir_.filename().string() +
                               "-ara-" + std::to_string(request.ara_dc_id) +
                               "-" + std::to_string(reader_id);
                    cfg.size = static_cast<uint32_t>(channel_count) * max_block;
                    std::vector<uint32_t> offsets(
                        static_cast<size_t>(channel_count));
                    for (int32_t c = 0; c < channel_count; ++c)
                        offsets[static_cast<size_t>(c)] =
                            static_cast<uint32_t>(c) * max_block;
                    cfg.input_offsets = {offsets};
                    cfg.output_offsets = {};
                    const uint32_t max_samples = max_block / bytes_per_sample;
                    {
                        std::lock_guard shm_lock(
                            proxy->audio_reader_shm_mutex_);
                        proxy->audio_reader_shm_buffers_.emplace(
                            reader_id, std::make_shared<AudioShmBuffer>(cfg));
                        proxy->audio_reader_max_samples_.emplace(
                            reader_id, max_samples);
                    }
                    return {reader_id, std::move(cfg)};
                },
                [&](const YaAra::DestroyAudioReader& request)
                    -> YaAra::DestroyAudioReader::Response {
                    auto proxy = resolve_proxy(request.ara_dc_id);
                    if (!proxy)
                        return Ack{};
                    ARA::ARAAudioReaderHostRef reader = nullptr;
                    {
                        std::lock_guard ref_lock(proxy->host_refs_mutex_);
                        auto it = proxy->audio_reader_host_refs_.find(
                            request.audio_reader_id);
                        if (it != proxy->audio_reader_host_refs_.end()) {
                            reader = it->second;
                            proxy->audio_reader_host_refs_.erase(it);
                        }
                    }
                    if (reader && proxy->host_instance_ &&
                        proxy->host_instance_->audioAccessControllerInterface)
                        proxy->host_instance_->audioAccessControllerInterface
                            ->destroyAudioReader(
                                proxy->host_instance_->audioAccessControllerHostRef,
                                reader);
                    {
                        std::lock_guard shm_lock(
                            proxy->audio_reader_shm_mutex_);
                        proxy->audio_reader_shm_buffers_.erase(
                            request.audio_reader_id);
                        proxy->audio_reader_max_samples_.erase(
                            request.audio_reader_id);
                    }
                    return Ack{};
                },
                [&](const YaAra::ReadAudioSamples& request)
                    -> YaAra::ReadAudioSamples::Response {
                    auto proxy = resolve_proxy(request.ara_dc_id);
                    if (!proxy)
                        return {false};
                    ARA::ARAAudioReaderHostRef reader = nullptr;
                    {
                        std::lock_guard ref_lock(proxy->host_refs_mutex_);
                        auto it = proxy->audio_reader_host_refs_.find(
                            request.audio_reader_host_ref);
                        if (it == proxy->audio_reader_host_refs_.end())
                            return {false};
                        reader = it->second;
                    }
                    std::shared_ptr<AudioShmBuffer> shm;
                    int32_t channel_count = 0;
                    {
                        std::lock_guard shm_lock(
                            proxy->audio_reader_shm_mutex_);
                        auto it = proxy->audio_reader_shm_buffers_.find(
                            request.audio_reader_host_ref);
                        if (it == proxy->audio_reader_shm_buffers_.end())
                            return {false};
                        shm = it->second;
                        channel_count = static_cast<int32_t>(
                            shm->config_.input_offsets.empty()
                                ? 0
                                : shm->config_.input_offsets[0].size());
                        auto ms_it = proxy->audio_reader_max_samples_.find(
                            request.audio_reader_host_ref);
                        const uint32_t max_samples =
                            ms_it != proxy->audio_reader_max_samples_.end()
                                ? ms_it->second
                                : 0;
                        if (request.sample_count <= 0 ||
                            static_cast<uint32_t>(request.sample_count) >
                                max_samples)
                            return {false};
                    }
                    const size_t bytes_per_sample =
                        request.use_64bit ? sizeof(double) : sizeof(float);
                    const size_t bytes_per_channel =
                        static_cast<size_t>(request.sample_count) *
                        bytes_per_sample;
                    if (!proxy->host_instance_ ||
                        !proxy->host_instance_->audioAccessControllerInterface) {
                        for (int32_t c = 0; c < channel_count; ++c) {
                            void* dst = request.use_64bit
                                ? static_cast<void*>(shm->input_channel_ptr<double>(
                                      0, static_cast<uint32_t>(c)))
                                : static_cast<void*>(shm->input_channel_ptr<float>(
                                      0, static_cast<uint32_t>(c)));
                            std::memset(dst, 0, bytes_per_channel);
                        }
                        return {false};
                    }
                    std::vector<void*> buffers(
                        static_cast<size_t>(channel_count));
                    for (int32_t c = 0; c < channel_count; ++c) {
                        buffers[static_cast<size_t>(c)] =
                            request.use_64bit
                                ? static_cast<void*>(shm->input_channel_ptr<double>(
                                      0, static_cast<uint32_t>(c)))
                                : static_cast<void*>(shm->input_channel_ptr<float>(
                                      0, static_cast<uint32_t>(c)));
                    }
                    const ARA::ARABool ok =
                        proxy->host_instance_->audioAccessControllerInterface
                            ->readAudioSamples(
                                proxy->host_instance_
                                    ->audioAccessControllerHostRef,
                                reader,
                                static_cast<ARA::ARASamplePosition>(
                                    request.sample_position),
                                static_cast<ARA::ARASampleCount>(
                                    request.sample_count),
                                buffers.data());
                    if (!ok) {
                        for (int32_t c = 0; c < channel_count; ++c)
                            std::memset(buffers[static_cast<size_t>(c)], 0,
                                        bytes_per_channel);
                    }
                    return {ok != ARA::kARAFalse};
                },
#endif  // WITH_ARA
            };
        sockets_.plugin_host_callback_.receive_messages(
            std::pair<Vst3Logger&, bool>(logger_, false),
            [&]<typename T>(T& request) -> typename T::Response {
#ifdef WITH_ARA
                // These callbacks are only allowed while the host waits in
                // certain document controller calls, and that is where a
                // plugin on Windows makes them: on the host thread that is in
                // the call. Those calls are sent with
                // `send_mutually_recursive_message()`, so that thread can run
                // them here.
                if constexpr (ara_callback_runs_on_calling_thread<T>) {
                    if (auto response = maybe_run_on_mutual_recursion_thread(
                            [&]() -> typename T::Response {
                                return handlers(request);
                            })) {
                        return std::move(*response);
                    }
                }
#endif
                return handlers(request);
            });
    });
}

Vst3PluginBridge::~Vst3PluginBridge() noexcept {
#ifdef WITH_ARA
    // The factory trampolines call into this bridge, so they are handed back
    // first. A host still calling one afterwards gets null or nothing.
    {
        std::lock_guard lock(ara_factories_mutex_);
        for (const auto& [factory_id, state] : ara_factories_) {
            release_ara_factory_slot(state->slot);
        }
    }
#endif

    try {
        // Drop all work make sure all sockets are closed
        plugin_host_->terminate();
        io_context_.stop();
    } catch (const std::system_error&) {
        // It could be that the sockets have already been closed or that the
        // process has already exited (at which point we probably won't be
        // executing this, but maybe if all the stars align)
    }

    // The callback handler uses the plugin proxies and the plugin factory, which
    // are members declared after it and would be destroyed before the handler
    // gets joined. Terminating the host above ends the handler's loop.
    if (host_callback_handler_.joinable()) {
        if (host_callback_handler_.get_id() == std::this_thread::get_id()) {
            host_callback_handler_.detach();
        } else {
            host_callback_handler_.join();
        }
    }
}

Steinberg::IPluginFactory* Vst3PluginBridge::get_plugin_factory() {
    // This works the same way as the default implementation in
    // `public.sdk/source/main/pluginfactory.h`, with the exception that we back
    // the plugin factory with an `IPtr` ourselves so it cannot be freed before
    // `Vst3PluginBridge` gets freed. This is needed for REAPER as REAPER does
    // not call `ModuleExit()`.
    if (!plugin_factory_) {
        // Set up the plugin factory, since this is the first thing the host
        // will request after loading the module. Host callback handlers should
        // have started before this since the Wine plugin host will request a
        // copy of the configuration during its initialization.
        // This is called from a C entry point, so nothing may be thrown from
        // here. Without a factory the host treats the plugin as failed to load.
        std::optional<Vst3PluginFactoryProxy::ConstructArgs> factory_args;
        try {
            with_live_host([&]() {
                factory_args = sockets_.host_plugin_control_.send_message(
                    Vst3PluginFactoryProxy::Construct{},
                    std::pair<Vst3Logger&, bool>(logger_, true));
            });
        } catch (const std::exception& error) {
            generic_logger_.log(
                "Failed to fetch the plugin factory from the Wine host: " +
                std::string(error.what()));
        }

        if (!factory_args) {
            return nullptr;
        }

        try {
            plugin_factory_ = Steinberg::owned(new Vst3PluginFactoryProxyImpl(
                *this, std::move(*factory_args)));
        } catch (const std::exception& error) {
            generic_logger_.log("Failed to create the plugin factory proxy: " +
                                std::string(error.what()));
            return nullptr;
        }
    }

    // Because we're returning a raw pointer, we have to increase the reference
    // count ourselves
    plugin_factory_->addRef();

    return plugin_factory_;
}

std::pair<Vst3PluginProxyImpl&, std::shared_lock<std::shared_mutex>>
Vst3PluginBridge::get_proxy(size_t instance_id) {
    std::shared_lock lock(plugin_proxies_mutex_);

    return std::pair<Vst3PluginProxyImpl&, std::shared_lock<std::shared_mutex>>(
        plugin_proxies_.at(instance_id).get(), std::move(lock));
}

void Vst3PluginBridge::register_plugin_proxy(
    Vst3PluginProxyImpl& proxy_object) {
    std::unique_lock lock(plugin_proxies_mutex_);

    plugin_proxies_.emplace(proxy_object.instance_id(),
                            std::ref<Vst3PluginProxyImpl>(proxy_object));

    // For optimization reaons we use dedicated sockets for functions that will
    // be run in the audio processing loop
    if (proxy_object.YaAudioProcessor::supported() ||
        proxy_object.YaComponent::supported()) {
        const auto remove_proxy = [&]() {
            sockets_.remove_audio_processor(proxy_object.instance_id());
            plugin_proxies_.erase(proxy_object.instance_id());
        };

        // The Wine host may have died since it created the object. The proxy's
        // constructor then throws, so it must not stay behind in this map.
        bool connected = false;
        try {
            connected = with_live_host([&]() {
                sockets_.add_audio_processor_and_connect(
                    proxy_object.instance_id());
            });
        } catch (...) {
            // `with_live_host()` only handles connection errors. Be sure to
            // remove the map entry for other errors as well, or a later
            // callback would dereference a destroyed proxy.
            remove_proxy();
            throw;
        }

        if (!connected) {
            remove_proxy();
            throw std::runtime_error("The Wine plugin host is gone");
        }
    }
}

void Vst3PluginBridge::unregister_plugin_proxy(
    Vst3PluginProxyImpl& proxy_object) {
    std::lock_guard lock(plugin_proxies_mutex_);

    plugin_proxies_.erase(proxy_object.instance_id());
    if (proxy_object.YaAudioProcessor::supported() ||
        proxy_object.YaComponent::supported()) {
        sockets_.remove_audio_processor(proxy_object.instance_id());
    }
}

#ifdef WITH_ARA

const ARA::ARADocumentControllerInstance*
Vst3PluginBridge::register_ara_document_controller(
    native_size_t ara_dc_id,
    const ARA::ARADocumentControllerHostInstance* host_instance,
    const ARA::ARAFactory* factory) {
    auto proxy = std::make_shared<AraDocumentControllerProxy>(*this, ara_dc_id);
    proxy->host_instance_ = host_instance;
    proxy->factory_ = factory;

    std::lock_guard lock(ara_document_controllers_mutex_);
    // Use operator[] so a stale entry from a removed+re-added plugin is
    // silently replaced rather than rejected.
    auto& slot = ara_document_controllers_[ara_dc_id];
    slot = std::move(proxy);
    return &slot->ara_dc_instance();
}

void Vst3PluginBridge::unregister_ara_document_controller(
    native_size_t ara_dc_id) {
    std::lock_guard lock(ara_document_controllers_mutex_);
    if (ara_document_controllers_.erase(ara_dc_id) == 0) {
        logger_.log("WARNING: unregister_ara_document_controller() called with "
                    "unknown ara_dc_id");
    }
}

std::shared_ptr<AraDocumentControllerProxy>
Vst3PluginBridge::find_ara_document_controller(
    ARA::ARADocumentControllerRef ref) noexcept {
    std::lock_guard lock(ara_document_controllers_mutex_);
    for (const auto& [id, ptr] : ara_document_controllers_) {
        if (ptr.get() ==
            reinterpret_cast<AraDocumentControllerProxy*>(ref))
            return ptr;
    }
    return nullptr;
}

void Vst3PluginBridge::flush_ara_batch(native_size_t ara_dc_id) {
    std::shared_ptr<AraDocumentControllerProxy> proxy;
    {
        std::lock_guard lock(ara_document_controllers_mutex_);
        if (const auto it = ara_document_controllers_.find(ara_dc_id);
            it != ara_document_controllers_.end()) {
            proxy = it->second;
        }
    }

    if (proxy) {
        proxy->flush_batch();
    }
}

const ARA::ARAFactory* Vst3PluginBridge::ara_factory(YaAraFactory&& factory) {
    std::lock_guard lock(ara_factories_mutex_);
    if (const auto it = ara_factories_.find(factory.factoryID);
        it != ara_factories_.end()) {
        return &it->second->factory;
    }

    auto state = std::make_unique<AraFactoryState>();
    state->description = std::move(factory);
    AraFactoryState* const state_ptr = state.get();
    state->slot = acquire_ara_factory_slot(AraFactorySlotCallbacks{
        .create_document_controller =
            [this, state_ptr](
                const ARA::ARADocumentControllerHostInstance* host_instance,
                const ARA::ARADocumentProperties* properties) {
                return create_ara_document_controller(
                    *state_ptr, host_instance, properties);
            },
        .initialize =
            [state_ptr](const ARA::ARAInterfaceConfiguration* configuration) {
                if (configuration &&
                    ARA_IMPLEMENTS_FIELD(configuration,
                                         ARAInterfaceConfiguration,
                                         desiredApiGeneration)) {
                    state_ptr->api_generation =
                        configuration->desiredApiGeneration;
                }
            },
        .uninitialize =
            [this, state_ptr]() {
                state_ptr->api_generation = 0;
                try {
                    send_message(YaAra::UninitializeAra{
                        .factory_id = state_ptr->description.factoryID});
                } catch (const std::exception&) {
                    // The Wine side is gone, so there is nothing left to
                    // uninitialize
                }
            },
    });
    if (state->slot < 0) {
        logger_.log(
            "WARNING: All ARA factory slots are in use, the ARA factory \"" +
            state->description.factoryID +
            "\" cannot create document controllers");
    }
    state->factory = state->description.to_ara_factory(state->slot);

    const ARA::ARAFactory* result = &state->factory;
    ara_factories_.emplace(state->description.factoryID, std::move(state));

    return result;
}

const ARA::ARADocumentControllerInstance*
Vst3PluginBridge::create_ara_document_controller(
    AraFactoryState& factory,
    const ARA::ARADocumentControllerHostInstance* host_instance,
    const ARA::ARADocumentProperties* properties) {
    if (!host_instance) {
        return nullptr;
    }

    const native_size_t ara_dc_id = next_ara_dc_id_.fetch_add(1);
    const ARA::ARADocumentControllerInstance* dc_instance = nullptr;
    try {
        const auto* model_update =
            ARA_IMPLEMENTS_FIELD(host_instance,
                                 ARADocumentControllerHostInstance,
                                 modelUpdateControllerInterface)
                ? host_instance->modelUpdateControllerInterface
                : nullptr;
        YaAra::CreateDocumentController request{
            .ara_dc_id = ara_dc_id,
            .factory_id = factory.description.factoryID,
            .document_properties = {},
            .api_generation = factory.api_generation.load(),
            .has_content_access =
                ARA_IMPLEMENTS_FIELD(host_instance,
                                     ARADocumentControllerHostInstance,
                                     contentAccessControllerInterface) &&
                host_instance->contentAccessControllerInterface,
            .has_model_update = model_update != nullptr,
            .has_playback_controller =
                ARA_IMPLEMENTS_FIELD(host_instance,
                                     ARADocumentControllerHostInstance,
                                     playbackControllerInterface) &&
                host_instance->playbackControllerInterface,
            .model_update_has_document_data_changed =
                model_update &&
                ARA_IMPLEMENTS_FIELD(model_update,
                                     ARAModelUpdateControllerInterface,
                                     notifyDocumentDataChanged) &&
                model_update->notifyDocumentDataChanged};
        if (properties &&
            ARA_IMPLEMENTS_FIELD(properties, ARADocumentProperties, name) &&
            properties->name) {
            request.document_properties.name = properties->name;
        }

        // Registered before the call, since the plugin may already call back
        // into the host while it creates the document controller
        dc_instance = register_ara_document_controller(
            ara_dc_id, host_instance, &factory.factory);
        const auto response = send_mutually_recursive_message(request);
        if (std::holds_alternative<uint64_t>(response)) {
            return dc_instance;
        }

        logger_.log(
            "WARNING: The plugin did not create an ARA document controller "
            "for \"" +
            factory.description.factoryID + "\"");
    } catch (const std::exception& error) {
        logger_.log(
            std::string("WARNING: Could not create an ARA document "
                        "controller: ") +
            error.what());
    }

    if (dc_instance) {
        unregister_ara_document_controller(ara_dc_id);
    }

    return nullptr;
}

#endif  // WITH_ARA
