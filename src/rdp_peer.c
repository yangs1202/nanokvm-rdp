#include "gateway_internal.h"
bool client_should_stop(Client* client)
{
	bool stopping = false;
	EnterCriticalSection(&client->lock);
	stopping = client->stopping;
	LeaveCriticalSection(&client->lock);
	return stopping;
}

void client_stop(Client* client)
{
	EnterCriticalSection(&client->lock);
	client->stopping = true;
	LeaveCriticalSection(&client->lock);
	if (client->output_wakeup)
		(void)SetEvent(client->output_wakeup);
	if (client->shutdown_event)
		(void)SetEvent(client->shutdown_event);
	if (client->avc_ack_event)
		(void)SetEvent(client->avc_ack_event);
}

static bool client_force_source_desktop_size(Client* client)
{
	rdpSettings* settings = client->context.settings;
	rdpUpdate* update = client->context.update;
	const uint32_t width = client->server->config.width;
	const uint32_t height = client->server->config.height;
	if (!settings || !update || !update->DesktopResize)
		return false;
	if (freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth) == width &&
	    freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight) == height)
		return true;
	if (!freerdp_settings_set_uint32(settings, FreeRDP_DesktopWidth, width) ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_DesktopHeight, height) ||
	    !update->DesktopResize(update->context))
		return false;
	gateway_log("INFO", "RDP desktop을 NanoKVM 원본 1920x1080으로 재협상");
	return true;
}

static bool client_set_render_size(Client* client)
{
	const rdpSettings* settings = client->context.settings;
	if (!settings)
		return false;
	const uint32_t width = freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
	const uint32_t height = freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);
	if (width == 0 || height == 0 || width > UINT16_MAX || height > UINT16_MAX)
		return false;
	client->render_width = (uint16_t)width;
	client->render_height = (uint16_t)height;
	gateway_log("INFO", "RDP 협상 desktop %ux%u에 맞춰 gateway bitmap을 확대합니다",
	            width, height);
	return true;
}

static BOOL client_context_new(freerdp_peer* peer, rdpContext* context)
{
	Client* client = (Client*)context;
	Server* server = (Server*)peer->ContextExtra;
	if (!server || !InitializeCriticalSectionAndSpinCount(&client->lock, 4000))
		return FALSE;
	if (!InitializeCriticalSectionAndSpinCount(&client->output_lock, 4000))
	{
		DeleteCriticalSection(&client->lock);
		return FALSE;
	}
	client->output_lock_ready = true;
	client->server = server;
	client->peer = peer;
	client->shutdown_event = CreateEvent(NULL, TRUE, FALSE, NULL);
	/* WinPR does not implement auto-reset events, and a wait leaves the event
	 * signaled. Use manual reset; each waiter resets before it checks state. */
	client->output_wakeup = CreateEvent(NULL, TRUE, FALSE, NULL);
	client->avc_ack_event = CreateEvent(NULL, TRUE, FALSE, NULL);
	if (!client->shutdown_event || !client->output_wakeup || !client->avc_ack_event)
		goto fail;
	client->need_idr = true;
	input_router_init(&client->input_router, server->config.width, server->config.height,
	                  server->config.swap_alt_command);
	if (server->config.direct_gfx)
	{
		client->vcm = WTSOpenServerA((LPSTR)context);
		if (!client->vcm || client->vcm == INVALID_HANDLE_VALUE)
			goto fail;
	}

	return TRUE;

fail:
	return FALSE;
}

/* Called under Server.lock. A cleared pending peer can no longer claim the device. */
static void release_peer_socket(PeerWorker* worker)
{
	if (worker->peer)
	{
		(void)close(worker->socket);
		worker->peer = NULL;
	}
}

/* The listener joins pending negotiations. Only the pending peer joins the
 * active worker, or the listener at shutdown after joining the pending peer. */
static bool join_peer(Server* server, PeerWorker* worker, bool interrupt)
{
	EnterCriticalSection(&server->lock);
	HANDLE thread = worker->thread;
	if (interrupt && worker->peer)
	{
		(void)shutdown(worker->socket, SHUT_RDWR);
		release_peer_socket(worker);
	}
	LeaveCriticalSection(&server->lock);
	if (!thread)
		return true;

	DWORD status = WaitForSingleObject(thread, PEER_SHUTDOWN_JOIN_TIMEOUT_MS);
	if (status == WAIT_TIMEOUT && !interrupt)
	{
		/* A stalled transport write may keep the peer from seeing its event. */
		EnterCriticalSection(&server->lock);
		if (worker->peer)
			(void)shutdown(worker->socket, SHUT_RDWR);
		LeaveCriticalSection(&server->lock);
		status = WaitForSingleObject(thread, PEER_SHUTDOWN_JOIN_TIMEOUT_MS);
	}
	if (status != WAIT_OBJECT_0)
	{
		gateway_log("ERROR", "RDP peer thread 종료 대기 실패");
		return false;
	}
	EnterCriticalSection(&server->lock);
	worker->thread = NULL;
	LeaveCriticalSection(&server->lock);
	(void)CloseHandle(thread);
	return true;
}

bool server_stop_peers(Server* server)
{
	return join_peer(server, &server->pending_peer, true) &&
	       join_peer(server, &server->active_peer, true);
}

static bool client_claim_active(Client* client)
{
	Server* server = client->server;
	EnterCriticalSection(&server->lock);
	if (stop_requested || server->pending_peer.peer != client->peer)
	{
		LeaveCriticalSection(&server->lock);
		return false;
	}
	if (server->active)
	{
		server->active->replaced = true;
		(void)SetEvent(server->active->shutdown_event);
		gateway_log("INFO", "새 RDP 연결이 기존 세션을 인계합니다");
	}
	LeaveCriticalSection(&server->lock);

	if (!join_peer(server, &server->active_peer, false))
		return false;

	EnterCriticalSection(&server->lock);
	const bool current = !stop_requested && server->pending_peer.peer == client->peer;
	if (current)
	{
		server->active_peer = server->pending_peer;
		server->pending_peer = (PeerWorker){ 0 };
		server->active = client;
		client->owns_active_client = true;
	}
	LeaveCriticalSection(&server->lock);
	return current;
}

static void client_context_free(freerdp_peer* peer, rdpContext* context)
{
	(void)peer;
	Client* client = (Client*)context;
	if (!client->server)
		return; /* Context initialization failed before the locks were ready. */
	if (client->owns_active_client)
	{
		(void)client_release_all_inputs(client, NULL);
		(void)server_set_stream_requested(client->server, false);
		restore_http_stream(client->server);
		EnterCriticalSection(&client->server->lock);
		client->server->active = NULL;
		LeaveCriticalSection(&client->server->lock);
	}
	if (client->shutdown_event)
		(void)CloseHandle(client->shutdown_event);
	if (client->output_wakeup)
		(void)CloseHandle(client->output_wakeup);
	if (client->avc_ack_event)
		(void)CloseHandle(client->avc_ack_event);
	if (client->gfx)
		rdpgfx_server_context_free(client->gfx);
	if (client->rfx)
		rfx_context_free(client->rfx);
	if (client->nsc)
		nsc_context_free(client->nsc);
	if (client->progressive)
		progressive_context_free(client->progressive);
	if (client->bitmap_stream)
		Stream_Free(client->bitmap_stream, TRUE);
	av_frame_free(&client->pending_decoded);
	av_frame_free(&client->pending_next_decoded);
	ffmpeg_converter_free(&client->converter);
	free(client->previous_bitmap);
	free(client->classic_encoded);
	if (client->vcm && client->vcm != INVALID_HANDLE_VALUE)
		WTSCloseServer(client->vcm);
	h264_parameter_sets_free(&client->parameter_sets);
	if (client->output_lock_ready)
		DeleteCriticalSection(&client->output_lock);
	DeleteCriticalSection(&client->lock);
	gateway_log("INFO", "RDP client 연결 종료");
}

static bool client_prepare_gfx(Client* client)
{
	if (client->gfx)
		return true;
	client->gfx = rdpgfx_server_context_new(client->vcm);
	if (!client->gfx)
		return false;
	client->gfx->rdpcontext = &client->context;
	client->gfx->custom = client;
	client->gfx->CapsAdvertise = on_gfx_caps_advertise;
	client->gfx->FrameAcknowledge = on_gfx_frame_ack;
	if (!client->gfx->Initialize || !client->gfx->Initialize(client->gfx, TRUE))
		return false;
	client->direct_gfx_active = true;
	return true;
}

static bool client_prepare_bitmap(Client* client)
{
	const rdpSettings* settings = client->context.settings;
	if (!settings)
		return false;
	client->bitmap_fallback_active = true;
	client->bitmap_uses_rfx = bitmap_stream_rfx_supported(settings);
	if (client->bitmap_uses_rfx)
	{
		client->rfx = rfx_context_new_ex(
		    TRUE, freerdp_settings_get_uint32(settings, FreeRDP_ThreadingFlags));
		if (!client->rfx || !rfx_context_reset(client->rfx, client->render_width,
		                                      client->render_height))
			return false;
	}
	else if (bitmap_stream_nsc_supported(settings))
	{
		client->nsc = nsc_context_new();
		if (!client->nsc)
			return false;
	}
	else
	{
		/* Jump Desktop advertises neither SurfaceCommands nor BitmapCodecs and
		 * rejects the RDPGFX channel, so classic 16-bit BitmapUpdate is the
		 * only path it can decode. */
		const uint32_t color_depth = freerdp_settings_get_uint32(settings, FreeRDP_ColorDepth);
		client->classic_encoded = calloc(CLASSIC_BITMAP_BATCH, CLASSIC_TILE_MAX_ENCODED);
		if (!client->classic_encoded)
			return false;
		if (color_depth != 16 && color_depth != 24 && color_depth != 32)
		{
			gateway_log("ERROR", "client가 지원하지 않는 classic bitmap 색 깊이를 요청했습니다");
			return false;
		}
		if (color_depth == 24 &&
		    !freerdp_settings_set_uint32((rdpSettings*)settings, FreeRDP_ColorDepth, 16))
			return false;
		gateway_log("INFO", "RemoteFX/NSCodec 없이 16-bit raw BitmapUpdate 경로를 사용합니다");
	}
	if (client->bitmap_uses_rfx || client->nsc)
	{
		client->bitmap_stream = Stream_New(NULL, 65536);
		if (!client->bitmap_stream)
			return false;
	}
	client->video_thread = CreateThread(NULL, 0, bitmap_video_thread, client, 0, NULL);
	if (!client->video_thread)
		return false;
	if (!client->output_thread)
	{
		client->output_thread = CreateThread(NULL, 0, output_thread, client, 0, NULL);
		if (!client->output_thread)
			return false;
	}
	if (!server_set_stream_requested(client->server, true))
	{
		gateway_log("ERROR", "NanoKVM agent에 START_STREAM을 보낼 수 없습니다");
		return false;
	}
	if (client->output_wakeup)
		(void)SetEvent(client->output_wakeup);
	return true;
}

static BOOL peer_post_connect(freerdp_peer* peer)
{
	Client* client = (Client*)peer->context;
	if (!client_force_source_desktop_size(client))
		return FALSE;
	if (!client_set_render_size(client))
		return FALSE;
	if (!client_claim_active(client))
		return FALSE;
	peer->context->input->KeyboardEvent = on_keyboard;
	peer->context->input->UnicodeKeyboardEvent = on_unicode_keyboard;
	peer->context->input->MouseEvent = on_mouse;
	peer->context->input->RelMouseEvent = on_relative_mouse;
	peer->context->input->ExtendedMouseEvent = on_extended_mouse;
	peer->context->input->SynchronizeEvent = on_synchronize;
	if (client->server->config.direct_gfx)
	{
		if (!client_prepare_gfx(client))
			return FALSE;
		client->gfx_wait_started_at = monotonic_milliseconds();
		gateway_log("INFO", "RDP session activation 완료; RDPGFX dynamic channel open 대기 중");
	}
	else
	{
		if (!client_prepare_bitmap(client))
			return FALSE;
		gateway_log("INFO", "RDP session activation 완료; RTP/H.264 bitmap backend 시작");
	}
	return TRUE;
}

static bool client_process_dynamic_channels(Client* client)
{
	if (client->gfx_wait_started_at == 0 ||
	    !WTSVirtualChannelManagerIsChannelJoined(client->vcm, DRDYNVC_SVC_CHANNEL_NAME))
		return true;

	/* FreeRDP sends the drdynvc capability request only from ManagerOpen.
	 * Joining the static channel does not start that exchange, so state stays
	 * NONE and graphics Open() cannot succeed. */
	if (!client->drdynvc_open_attempted)
	{
		client->drdynvc_open_attempted = true;
		if (!WTSVirtualChannelManagerOpen(client->vcm))
		{
			gateway_log("ERROR", "drdynvc capability request 전송 실패");
			return false;
		}
		gateway_log("INFO", "drdynvc capability request 전송 state=%u",
		            (unsigned)WTSVirtualChannelManagerGetDrdynvcState(client->vcm));
	}

	/* Flush only when the queue is ready. A large frame write blocks this thread,
	 * and FreeRDP treats a client read that waits longer than 100 ms as fatal. */
	const HANDLE channel_event = WTSVirtualChannelManagerGetEventHandle(client->vcm);
	if (channel_event && WaitForSingleObject(channel_event, 0) == WAIT_OBJECT_0 &&
	    !WTSVirtualChannelManagerCheckFileDescriptor(client->vcm))
		return false;

	if (!client->gfx)
		return true;
	if (!client->gfx_opened &&
	    WTSVirtualChannelManagerGetDrdynvcState(client->vcm) == DRDYNVC_STATE_READY)
	{
		if (!client->gfx->Open || !client->gfx->Open(client->gfx))
		{
			gateway_log("ERROR", "RDPGFX dynamic channel open 실패");
			return false;
		}
		client->gfx_opened = true;
		client->gfx_opened_at = monotonic_milliseconds();
		gateway_log("INFO", "RDPGFX dynamic channel open 완료; client capability 대기 중");
	}
	if (client->gfx_opened)
	{
		HANDLE event = rdpgfx_server_get_event_handle(client->gfx);
		if (event && WaitForSingleObject(event, 0) == WAIT_OBJECT_0)
		{
			const UINT error = rdpgfx_server_handle_messages(client->gfx);
			if (error != CHANNEL_RC_OK)
			{
				gateway_log("ERROR", "RDPGFX channel message 처리 실패");
				return false;
			}
		}
	}
	return true;
}

static bool client_check_gfx_timeout(Client* client)
{
	if (!client->direct_gfx_active || client->gfx_wait_started_at == 0 || client->gfx_ready)
		return true;
	const uint64_t now = monotonic_milliseconds();
	const uint64_t started_at = client->gfx_opened ? client->gfx_opened_at : client->gfx_wait_started_at;
	const rdpSettings* settings = client->context.settings;
	/* A client without RemoteFX and NSCodec cannot take surface commands, so
	 * it never opens RDPGFX either. Switch it to classic bitmap soon. */
	const bool classic_only = settings && !bitmap_stream_rfx_supported(settings) &&
	                          !bitmap_stream_nsc_supported(settings);
	if (now - started_at <= (classic_only ? 3000U : 15000U))
		return true;
	if (classic_only)
	{
		client->direct_gfx_active = false;
		client->gfx_wait_started_at = 0;
		if (!client_prepare_bitmap(client))
		{
			gateway_log("ERROR", "RDPGFX 미지원 client의 classic bitmap fallback을 시작할 수 없습니다");
			return false;
		}
		gateway_log("INFO", "RDPGFX를 쓰지 않는 client를 classic bitmap backend로 전환합니다");
		return true;
	}
	gateway_log("ERROR",
	            "RDPGFX 준비 실패로 연결을 종료합니다 opened=%u state=%u waited_ms=%llu",
	            (unsigned)client->gfx_opened,
	            (unsigned)WTSVirtualChannelManagerGetDrdynvcState(client->vcm),
	            (unsigned long long)(now - client->gfx_wait_started_at));
	return false;
}

static bool configure_peer(freerdp_peer* peer, Server* server)
{
	peer->ContextSize = sizeof(Client);
	peer->ContextNew = client_context_new;
	peer->ContextFree = client_context_free;
	if (!freerdp_peer_context_new(peer))
		return false;

	rdpSettings* settings = peer->context->settings;
	rdpPrivateKey* private_key = freerdp_key_new_from_file(server->config.private_key);
	rdpCertificate* certificate = freerdp_certificate_new_from_file(server->config.certificate);
	if (!private_key || !certificate)
		return false;
	if (!freerdp_settings_set_pointer_len(settings, FreeRDP_RdpServerRsaKey, private_key, 1) ||
	    !freerdp_settings_set_pointer_len(settings, FreeRDP_RdpServerCertificate, certificate, 1) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_RdpSecurity, FALSE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_TlsSecurity, TRUE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_NlaSecurity, FALSE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_SupportGraphicsPipeline,
	                               server->config.direct_gfx) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_GfxH264, server->config.direct_gfx) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_GfxAVC444, server->config.direct_gfx) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_GfxAVC444v2, server->config.direct_gfx) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_GfxProgressive,
	                               server->config.direct_gfx) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_GfxProgressiveV2,
	                               server->config.direct_gfx) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_RemoteFxCodec, TRUE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_NSCodec, TRUE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_DrawAllowDynamicColorFidelity, TRUE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_DrawAllowColorSubsampling, TRUE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_DrawAllowSkipAlpha, TRUE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_FrameMarkerCommandEnabled,
	                               server->config.direct_gfx) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_SurfaceFrameMarkerEnabled,
	                               server->config.direct_gfx) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_HasExtendedMouseEvent, TRUE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_HasHorizontalWheel, TRUE) ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_KeyboardLayout, 0x00000412U) ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_KeyboardType, 4) ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_KeyboardSubType, 0) ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_KeyboardFunctionKey, 12) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_HasRelativeMouseEvent, TRUE) ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_DesktopWidth, server->config.width) ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_DesktopHeight, server->config.height) ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_ColorDepth, 32) ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_MultifragMaxRequestSize, 0xFFFFFFU) ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_OsMajorType, OSMAJORTYPE_WINDOWS) ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_OsMinorType, OSMINORTYPE_WINDOWS_NT))
		return false;

	peer->PostConnect = peer_post_connect;
	return peer->Initialize(peer) == TRUE;
}

static DWORD WINAPI peer_thread(LPVOID argument)
{
	freerdp_peer* peer = (freerdp_peer*)argument;
	Server* server = (Server*)peer->ContextExtra;
	if (!configure_peer(peer, server))
		goto out;

	Client* client = (Client*)peer->context;
	gateway_log("INFO", "TLS RDP client 연결 수락");
	while (!stop_requested && !client_should_stop(client))
	{
		HANDLE handles[MAX_EVENT_HANDLES] = WINPR_C_ARRAY_INIT;
		DWORD count = peer->GetEventHandles(peer, handles, ARRAYSIZE(handles));
		if (count == 0)
			break;
		if (client->direct_gfx_active)
		{
			if (count >= ARRAYSIZE(handles))
				break;
			handles[count++] = WTSVirtualChannelManagerGetEventHandle(client->vcm);
		}
		if (count >= ARRAYSIZE(handles))
			break;
		handles[count++] = client->shutdown_event;
		/* Frame writes run on output_thread. This loop only reads input so a
		 * slow mobile socket cannot stall mouse events for the write duration. */
		const DWORD status = WaitForMultipleObjects(count, handles, FALSE, 50);
		if (status == WAIT_FAILED)
			break;
		if (WaitForSingleObject(client->shutdown_event, 0) == WAIT_OBJECT_0)
			break;
		if (!peer->CheckFileDescriptor(peer))
			break;
		if (client->direct_gfx_active && !client_process_dynamic_channels(client))
			break;
		if (peer->HasMoreToRead && peer->HasMoreToRead(peer) && !peer->CheckFileDescriptor(peer))
			break;
		if (client->direct_gfx_active && !client_check_gfx_timeout(client))
			break;
	}
	/* Stop output before Disconnect. IsWriteBlocked asserts if frontBio is
	 * already cleared, and that abort takes the whole gateway down. */
	client_stop(client);
	if (client->video_thread)
	{
		(void)WaitForSingleObject(client->video_thread, INFINITE);
		(void)CloseHandle(client->video_thread);
	}
	if (client->output_thread)
	{
		(void)WaitForSingleObject(client->output_thread, INFINITE);
		(void)CloseHandle(client->output_thread);
	}
	EnterCriticalSection(&server->lock);
	const bool replaced = client->replaced;
	LeaveCriticalSection(&server->lock);
	if (replaced)
	{
		freerdp_set_error_info(client->context.rdp, ERRINFO_DISCONNECTED_BY_OTHER_CONNECTION);
		(void)freerdp_send_error_info(client->context.rdp);
	}
out:
	if (peer->Disconnect)
		peer->Disconnect(peer);
	freerdp_peer_context_free(peer);
	EnterCriticalSection(&server->lock);
	if (server->pending_peer.peer == peer)
		release_peer_socket(&server->pending_peer);
	if (server->active_peer.peer == peer)
		release_peer_socket(&server->active_peer);
	LeaveCriticalSection(&server->lock);
	freerdp_peer_free(peer);
	return 0;
}

BOOL peer_accepted(freerdp_listener* listener, freerdp_peer* peer)
{
	Server* server = (Server*)listener->info;
	if (!join_peer(server, &server->pending_peer, true) || stop_requested)
		return FALSE;
	const int fd = dup(peer->sockfd);
	if (fd < 0)
		return FALSE;
	peer->ContextExtra = server;
	EnterCriticalSection(&server->lock);
	PeerWorker* pending = &server->pending_peer;
	pending->peer = peer;
	pending->socket = fd;
	pending->thread = CreateThread(NULL, 0, peer_thread, peer, 0, NULL);
	const bool started = pending->thread != NULL;
	if (!started)
		release_peer_socket(pending);
	LeaveCriticalSection(&server->lock);
	return started;
}
