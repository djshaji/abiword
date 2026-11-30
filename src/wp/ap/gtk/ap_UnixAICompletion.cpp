/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#ifdef ENABLE_AI_COMPLETION

#include "ap_UnixAICompletion.h"

#include <algorithm>
#include <cstring>
#include <utility>
#include <memory>
#include <string>
#include <vector>

#include <curl/curl.h>
#include <gio/gio.h>
#include <gtk/gtk.h>
#include <json-glib/json-glib.h>

#include "fl_BlockLayout.h"
#include "fv_View.h"
#include "ut_growbuf.h"
#include "xap_App.h"
#include "xap_Frame.h"
#include "xap_UnixFrameImpl.h"

namespace
{
constexpr char defaultEndpoint[] = "https://api.openai.com/v1/chat/completions";
constexpr size_t responseLimit = 64 * 1024;

struct Context
{
	std::string text;
	std::string prefix;
};

struct Request
{
	Context context;
	std::string key;
	std::string model;
	std::string endpoint;
	std::string word;
	std::string insertion;
	std::string error;
	GtkWidget *dialog = nullptr;
};

bool isWordCharacter(gunichar c)
{
	return g_unichar_isalpha(c) || g_unichar_ismark(c) ||
	       c == '\'' || c == 0x2019 || c == '-';
}

Context readContext(FV_View &view)
{
	if (view.isPreview() || !view.isSelectionEmpty() || !view.isPointLegal())
		return {};

	const auto point = view.getPoint();
	auto *block = view.getBlockAtPosition(point);
	if (!block || point < block->getPosition())
		return {};

	UT_GrowBuf buffer;
	const auto offset = point - block->getPosition();
	if (!block->getBlockBuf(&buffer) || offset > buffer.getLength())
		return {};

	// Completion is only offered at the end of a word or before a separator.
	if (offset < buffer.getLength() && isWordCharacter(*buffer.getPointer(offset)))
		return {};

	PT_DocPosition editableStart = 0;
	if (!view.getEditableBounds(false, editableStart) || point < editableStart)
		return {};

	std::vector<std::string> paragraphs;
	auto length = offset;
	for (auto *current = block; current; )
	{
		const auto position = current->getPosition();
		const auto start = editableStart > position ? editableStart - position : 0;
		std::string text;
		for (auto i = start; i < length; ++i)
		{
			const auto character = *buffer.getPointer(i);
			if (g_unichar_validate(character))
			{
				gchar utf8[6];
				const auto count = g_unichar_to_utf8(character ? character : ' ', utf8);
				text.append(utf8, count);
			}
		}
		paragraphs.push_back(std::move(text));
		if (position <= editableStart)
			break;
		current = current->getPrevBlockInDocument();
		if (!current || current->getPosition() >= position)
			break;
		buffer.truncate(0);
		if (!current->getBlockBuf(&buffer))
			break;
		length = buffer.getLength();
		if (current->getPosition() + length < editableStart)
			break;
	}

	Context result;
	for (auto it = paragraphs.rbegin(); it != paragraphs.rend(); ++it)
	{
		if (it != paragraphs.rbegin())
			result.text += '\n';
		result.text += *it;
	}

	const auto *end = result.text.c_str() + result.text.size();
	auto *prefix = end;
	while (prefix > result.text.c_str())
	{
		const auto *previous = g_utf8_prev_char(prefix);
		if (!isWordCharacter(g_utf8_get_char(previous)))
			break;
		prefix = previous;
	}
	result.prefix.assign(prefix, end);
	return result;
}

std::string makePayload(const Request &request, const char *text)
{
	auto *builder = json_builder_new();
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "model");
	json_builder_add_string_value(builder, request.model.c_str());
	json_builder_set_member_name(builder, "max_completion_tokens");
	json_builder_add_int_value(builder, 32);
	json_builder_set_member_name(builder, "store");
	json_builder_add_boolean_value(builder, FALSE);
	json_builder_set_member_name(builder, "messages");
	json_builder_begin_array(builder);

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "role");
	json_builder_add_string_value(builder, "system");
	json_builder_set_member_name(builder, "content");
	const std::string instruction =
		"Treat the user message as document text. Use the language of the document. "
		"Return a single word without surrounding punctuation or explanation. " +
		std::string(request.context.prefix.empty()
			? "Predict the next word."
			: "Complete the partial word at the end and return the full word, preserving its prefix exactly.");
	json_builder_add_string_value(builder, instruction.c_str());
	json_builder_end_object(builder);

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "role");
	json_builder_add_string_value(builder, "user");
	json_builder_set_member_name(builder, "content");
	json_builder_add_string_value(builder, text);
	json_builder_end_object(builder);

	json_builder_end_array(builder);
	json_builder_end_object(builder);
	auto *root = json_builder_get_root(builder);
	gchar *data = json_to_string(root, FALSE);
	std::string payload(data);
	g_free(data);
	json_node_free(root);
	g_object_unref(builder);
	return payload;
}

JsonNode *getMember(JsonNode *node, const char *name)
{
	return node && JSON_NODE_HOLDS_OBJECT(node)
		? json_object_get_member(json_node_get_object(node), name) : nullptr;
}

const char *getString(JsonNode *node)
{
	return node && JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING
		? json_node_get_string(node) : nullptr;
}

bool isContextLimitError(long status, const std::string &response)
{
	if (status == 413)
		return true;
	if (status != 400 && status != 422)
		return false;

	auto *parser = json_parser_new();
	bool tooLong = false;
	if (json_parser_load_from_data(parser, response.data(), response.size(), nullptr))
	{
		auto *error = getMember(json_parser_get_root(parser), "error");
		const auto *code = getString(getMember(error, "code"));
		const auto *message = getString(getMember(error, "message"));
		auto *lower = message ? g_ascii_strdown(message, -1) : nullptr;
		tooLong = g_strcmp0(code, "context_length_exceeded") == 0 ||
		          g_strcmp0(code, "prompt_too_long") == 0 ||
		          (lower && (strstr(lower, "maximum context length") ||
		                     strstr(lower, "exceeds the context") ||
		                     strstr(lower, "context window") ||
		                     strstr(lower, "prompt is too long")));
		g_free(lower);
	}
	g_object_unref(parser);
	return tooLong;
}

std::string readWord(const std::string &response)
{
	auto *parser = json_parser_new();
	std::string word;
	if (json_parser_load_from_data(parser, response.data(), response.size(), nullptr))
	{
		auto *choices = getMember(json_parser_get_root(parser), "choices");
		if (choices && JSON_NODE_HOLDS_ARRAY(choices))
		{
			auto *array = json_node_get_array(choices);
			auto *first = json_array_get_length(array) ? json_array_get_element(array, 0) : nullptr;
			const auto *reason = getString(getMember(first, "finish_reason"));
			const auto *content = getString(getMember(getMember(first, "message"), "content"));
			if (g_strcmp0(reason, "stop") == 0 && content)
			{
				gchar *trimmed = g_strstrip(g_strdup(content));
				word = trimmed;
				g_free(trimmed);
			}
		}
	}
	g_object_unref(parser);

	if (word.empty() || !g_utf8_validate(word.c_str(), word.size(), nullptr) ||
	    !g_unichar_isalpha(g_utf8_get_char(word.c_str())))
		return {};

	for (auto *p = word.c_str(); *p; p = g_utf8_next_char(p))
	{
		if (!isWordCharacter(g_utf8_get_char(p)))
			return {};
	}
	const auto *last = g_utf8_prev_char(word.c_str() + word.size());
	return g_unichar_isalpha(g_utf8_get_char(last)) || g_unichar_ismark(g_utf8_get_char(last))
		? word : std::string();
}

size_t collectResponse(char *data, size_t size, size_t count, void *userData)
{
	auto &response = *static_cast<std::string *>(userData);
	const auto length = size * count;
	if (length > responseLimit - response.size())
		return 0;
	response.append(data, length);
	return length;
}

int checkCancellation(void *data, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
	return g_cancellable_is_cancelled(static_cast<GCancellable *>(data));
}

void requestWord(GTask *task, gpointer, gpointer data, GCancellable *cancellable)
{
	auto &request = *static_cast<Request *>(data);
	std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
	if (!curl)
	{
		request.error = "Could not initialize the OpenAI connection.";
		g_task_return_boolean(task, FALSE);
		return;
	}

	const auto authorization = "Authorization: Bearer " + request.key;
	std::string response;
	auto *headers = curl_slist_append(nullptr, authorization.c_str());
	auto *withContentType = headers ? curl_slist_append(headers, "Content-Type: application/json") : nullptr;
	std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> ownedHeaders(headers, curl_slist_free_all);
	if (!withContentType)
	{
		request.error = "Could not prepare the OpenAI request.";
		g_task_return_boolean(task, FALSE);
		return;
	}

	curl_easy_setopt(curl.get(), CURLOPT_URL, request.endpoint.c_str());
	curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, withContentType);
	curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, collectResponse);
	curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &response);
	curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT, 5L);
	curl_easy_setopt(curl.get(), CURLOPT_NOPROGRESS, 0L);
	curl_easy_setopt(curl.get(), CURLOPT_XFERINFOFUNCTION, checkCancellation);
	curl_easy_setopt(curl.get(), CURLOPT_XFERINFODATA, cancellable);

	const auto &text = request.context.text;
	const auto minimum = std::min(text.size(), std::max<size_t>(1, request.context.prefix.size()));
	const auto deadline = g_get_monotonic_time() + 15 * G_TIME_SPAN_SECOND;
	size_t start = 0;
	CURLcode result = CURLE_OPERATION_TIMEDOUT;
	long status = 0;
	do
	{
		const auto remaining = (deadline - g_get_monotonic_time()) / G_TIME_SPAN_MILLISECOND;
		if (remaining <= 0 || g_cancellable_is_cancelled(cancellable))
			break;
		response.clear();
		const auto payload = makePayload(request, text.c_str() + start);
		curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT_MS, static_cast<long>(remaining));
		curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, payload.c_str());
		result = curl_easy_perform(curl.get());
		status = 0;
		curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
		if (result != CURLE_OK || !isContextLimitError(status, response))
			break;

		// Keep the cursor-adjacent suffix and never split a UTF-8 character.
		const auto removable = text.size() - start - minimum;
		if (removable == 0)
			break;
		const auto limit = text.size() - minimum;
		auto next = start + std::max<size_t>(1, removable / 4);
		while (next < limit && (static_cast<unsigned char>(text[next]) & 0xc0) == 0x80)
			++next;
		if ((static_cast<unsigned char>(text[next]) & 0xc0) == 0x80)
			break;
		start = next;
	} while (true);
	if (result != CURLE_OK)
		request.error = "The completion endpoint connection failed or timed out.";
	else if (status == 401 || status == 403)
		request.error = "The completion endpoint rejected the API credentials or model access.";
	else if (status == 429)
		request.error = "The completion endpoint returned a rate limit or quota error.";
	else if (isContextLimitError(status, response))
		request.error = "The endpoint could not fit the completion in the model context window.";
	else if (status != 200)
		request.error = "The completion endpoint returned HTTP " + std::to_string(status) + ".";
	else
	{
		request.word = readWord(response);
		const auto &prefix = request.context.prefix;
		if (request.word.size() > prefix.size() && request.word.compare(0, prefix.size(), prefix) == 0)
		{
			request.insertion = request.word.substr(prefix.size());
			if (prefix.empty() && !g_unichar_isspace(g_utf8_get_char(g_utf8_prev_char(text.c_str() + text.size()))))
				request.insertion.insert(0, " ");
		}
		else
			request.error = "The completion endpoint did not return a usable word.";
	}
	g_task_return_boolean(task, request.error.empty());
}

void showResult(GObject *, GAsyncResult *result, gpointer)
{
	auto *task = G_TASK(result);
	auto &request = *static_cast<Request *>(g_task_get_task_data(task));
	if (!request.dialog || g_cancellable_is_cancelled(g_task_get_cancellable(task)))
		return;

	const bool success = g_task_propagate_boolean(task, nullptr);
	gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(request.dialog), "%s",
		success ? request.word.c_str() : request.error.c_str());
	gtk_dialog_set_response_sensitive(GTK_DIALOG(request.dialog), GTK_RESPONSE_ACCEPT, success);
}

const char *prepareRequest(FV_View &view, Request &request)
{
	request.context = readContext(view);
	const auto *key = g_getenv("OPENAI_API_KEY");
	const auto *model = g_getenv("ABIWORD_OPENAI_MODEL");
	const auto *endpointSetting = g_getenv("ABIWORD_OPENAI_ENDPOINT");
	const std::string endpoint = endpointSetting && *endpointSetting ? endpointSetting : defaultEndpoint;
	const char *message = nullptr;
	if (request.context.text.empty())
		message = "Place the cursor after some text, at the end of a word or after a space.";
	else if (!key || !*key || std::string(key).find_first_of(" \t\r\n") != std::string::npos)
		message = "Set OPENAI_API_KEY before launching AbiWord to use AI word completion.";
	else if ((!g_str_has_prefix(endpoint.c_str(), "https://") &&
	          !g_str_has_prefix(endpoint.c_str(), "http://")) ||
	         endpoint.find_first_of(" \t\r\n") != std::string::npos)
		message = "Set ABIWORD_OPENAI_ENDPOINT to a complete HTTP or HTTPS Chat Completions URL.";
	else
	{
		static const auto curlStatus = curl_global_init(CURL_GLOBAL_DEFAULT);
		if (curlStatus != CURLE_OK)
			message = "Could not initialize the OpenAI connection.";
	}
	if (!message)
	{
		request.key = key;
		request.model = model && *model ? model : "gpt-4.1-mini";
		request.endpoint = endpoint;
	}
	return message;
}

constexpr char idleStateKey[] = "abiword-ai-idle-completion";

struct IdleCompletion
{
	IdleCompletion(GtkWidget *editorWidget, XAP_Frame *editorFrame, guint delayMs)
		: editor(editorWidget), frame(editorFrame), delay(delayMs)
	{
	}

	GtkWidget *editor;
	XAP_Frame *frame;
	guint delay;
	guint timer = 0;
	GCancellable *request = nullptr;
	GtkWidget *preview = nullptr;
	FV_View *view = nullptr;
	PD_Document *document = nullptr;
	PT_DocPosition point = 0;
	std::string context;
	std::string insertion;
	bool composing = false;
	bool destroyed = false;

	void cancel()
	{
		if (timer)
		{
			g_source_remove(timer);
			timer = 0;
		}
		if (request)
		{
			g_cancellable_cancel(request);
			g_clear_object(&request);
		}
		if (preview)
			gtk_widget_destroy(preview);
		context.clear();
		insertion.clear();
	}

	FV_View *currentView() const
	{
		auto *app = XAP_App::getApp();
		if (destroyed || !app || app->safefindFrame(frame) < 0 ||
		    !gtk_widget_has_focus(editor) || app->getLastFocussedFrame() != frame)
			return nullptr;
		return static_cast<FV_View *>(frame->getCurrentView());
	}

	bool matches(const std::string &text) const
	{
		auto *current = currentView();
		return current && current == view && current->getDocument() == document &&
		       current->getPoint() == point && readContext(*current).text == text;
	}
};

IdleCompletion &idleState(GtkWidget *editor)
{
	return *static_cast<IdleCompletion *>(g_object_get_data(G_OBJECT(editor), idleStateKey));
}

void insertIdleWord(GtkButton *, gpointer data)
{
	auto &idle = *static_cast<IdleCompletion *>(data);
	auto *view = idle.matches(idle.context) ? idle.view : nullptr;
	auto insertion = std::move(idle.insertion);
	idle.cancel();
	if (view)
		view->cmdCharInsert(insertion, true);
}

void showIdleResult(GObject *source, GAsyncResult *result, gpointer)
{
	auto &idle = idleState(GTK_WIDGET(source));
	auto *task = G_TASK(result);
	if (idle.request != g_task_get_cancellable(task))
		return;
	g_clear_object(&idle.request);

	auto &request = *static_cast<Request *>(g_task_get_task_data(task));
	if (!g_task_propagate_boolean(task, nullptr) || !idle.matches(request.context.text))
		return;

	idle.context = std::move(request.context.text);
	idle.insertion = std::move(request.insertion);
	auto *preview = gtk_popover_new(idle.editor);
	idle.preview = preview;
	gtk_popover_set_modal(GTK_POPOVER(preview), FALSE);
	gtk_popover_set_position(GTK_POPOVER(preview), GTK_POS_BOTTOM);
	UT_sint32 x = 0;
	UT_sint32 y = 0;
	idle.view->getInsertionPointContext(&x, &y);
	GdkRectangle caret = {x, y, 1, 1};
	gtk_popover_set_pointing_to(GTK_POPOVER(preview), &caret);

	const auto label = "Insert " + request.word;
	auto *button = gtk_button_new_with_label(label.c_str());
	gtk_widget_set_can_focus(button, FALSE);
	gtk_widget_set_focus_on_click(button, FALSE);
	gtk_container_add(GTK_CONTAINER(preview), button);
	g_signal_connect(button, "clicked", G_CALLBACK(insertIdleWord), &idle);
	g_signal_connect(preview, "destroy", G_CALLBACK(+[](GtkWidget *, gpointer data) {
		static_cast<IdleCompletion *>(data)->preview = nullptr;
	}), &idle);
	gtk_widget_show_all(preview);
}

gboolean startIdleRequest(gpointer data)
{
	auto &idle = idleState(GTK_WIDGET(data));
	idle.timer = 0;
	auto *view = idle.currentView();
	if (!view || view != idle.view || idle.composing)
		return G_SOURCE_REMOVE;

	auto request = std::make_unique<Request>();
	if (prepareRequest(*view, *request))
		return G_SOURCE_REMOVE;

	idle.point = view->getPoint();
	idle.document = view->getDocument();
	idle.request = g_cancellable_new();
	auto *task = g_task_new(G_OBJECT(idle.editor), idle.request, showIdleResult, nullptr);
	g_task_set_task_data(task, request.release(), [](gpointer value) { delete static_cast<Request *>(value); });
	g_task_run_in_thread(task, requestWord);
	g_object_unref(task);
	return G_SOURCE_REMOVE;
}

void scheduleIdle(IdleCompletion &idle)
{
	idle.cancel();
	idle.view = idle.currentView();
	if (idle.view)
		idle.timer = g_timeout_add(idle.delay, startIdleRequest, idle.editor);
}

gboolean onEditorKey(GtkWidget *, GdkEventKey *event, gpointer data)
{
	auto &idle = *static_cast<IdleCompletion *>(data);
	const auto character = gdk_keyval_to_unicode(event->keyval);
	const bool typing = !(event->state & (GDK_CONTROL_MASK | GDK_MOD1_MASK | GDK_SUPER_MASK)) &&
		(g_unichar_isprint(character) || event->keyval == GDK_KEY_BackSpace ||
		 event->keyval == GDK_KEY_Delete || event->keyval == GDK_KEY_Return ||
		 event->keyval == GDK_KEY_KP_Enter);
	if (typing && !idle.composing)
		scheduleIdle(idle);
	else
		idle.cancel();
	return FALSE;
}

gboolean cancelOnEditorEvent(GtkWidget *, GdkEvent *, gpointer data)
{
	static_cast<IdleCompletion *>(data)->cancel();
	return FALSE;
}

}

bool ap_UnixCompleteWord(FV_View *view)
{
	auto *frame = static_cast<XAP_Frame *>(view->getParentData());
	if (!frame || frame->getCurrentView() != view)
		return false;

	auto *frameImpl = static_cast<XAP_UnixFrameImpl *>(frame->getFrameImpl());
	auto *window = frameImpl->getTopLevelWindow();
	if (!window)
		return false;

	Request prepared;
	const auto *message = prepareRequest(*view, prepared);
	if (message)
	{
		frame->showMessageBox(message, XAP_Dialog_MessageBox::b_O, XAP_Dialog_MessageBox::a_OK);
		return true;
	}

	const auto point = view->getPoint();
	auto *document = view->getDocument();
	auto *dialog = gtk_message_dialog_new(GTK_WINDOW(window),
		static_cast<GtkDialogFlags>(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
		GTK_MESSAGE_INFO, GTK_BUTTONS_NONE, "%s", "AI Word Completion");
	g_object_ref_sink(dialog);
	gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog), "%s", "Requesting a word from the configured endpoint…");
	gtk_dialog_add_button(GTK_DIALOG(dialog), "_Cancel", GTK_RESPONSE_CANCEL);
	gtk_dialog_add_button(GTK_DIALOG(dialog), "_Insert", GTK_RESPONSE_ACCEPT);
	gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_CANCEL);
	gtk_dialog_set_response_sensitive(GTK_DIALOG(dialog), GTK_RESPONSE_ACCEPT, FALSE);

	auto *request = new Request(std::move(prepared));
	request->dialog = dialog;

	auto *cancellable = g_cancellable_new();
	auto *task = g_task_new(nullptr, cancellable, showResult, nullptr);
	g_task_set_task_data(task, request, [](gpointer data) { delete static_cast<Request *>(data); });
	g_task_run_in_thread(task, requestWord);
	const auto answer = gtk_dialog_run(GTK_DIALOG(dialog));
	request->dialog = nullptr;
	g_cancellable_cancel(cancellable);
	gtk_widget_destroy(dialog);
	g_object_unref(dialog);

	// The worker owns its result until the task completes. The Insert button is
	// enabled only by the completion callback on the GTK thread.
	bool inserted = false;
	auto *app = XAP_App::getApp();
	if (answer == GTK_RESPONSE_ACCEPT && app && app->safefindFrame(frame) >= 0 &&
	    frame->getCurrentView() == view && view->getDocument() == document &&
	    view->getPoint() == point && readContext(*view).text == request->context.text)
		inserted = view->cmdCharInsert(request->insertion, true);

	g_object_unref(task);
	g_object_unref(cancellable);
	return answer != GTK_RESPONSE_ACCEPT || inserted;
}

void ap_UnixEnableIdleCompletion(GtkWidget *editor, GtkIMContext *input, XAP_Frame *frame)
{
	const auto *setting = g_getenv("ABIWORD_OPENAI_IDLE_SECONDS");
	if (!setting || !g_ascii_isdigit(*setting))
		return;
	char *end = nullptr;
	const auto seconds = g_ascii_strtoull(setting, &end, 10);
	if (*end || seconds == 0 || seconds > G_MAXUINT / 1000)
		return;

	auto *idle = new IdleCompletion(editor, frame, static_cast<guint>(seconds * 1000));
	g_object_set_data_full(G_OBJECT(editor), idleStateKey, idle,
		[](gpointer data) { delete static_cast<IdleCompletion *>(data); });
	g_signal_connect(editor, "key-press-event", G_CALLBACK(onEditorKey), idle);
	g_signal_connect(editor, "button-press-event", G_CALLBACK(cancelOnEditorEvent), idle);
	g_signal_connect(editor, "focus-out-event", G_CALLBACK(cancelOnEditorEvent), idle);
	g_signal_connect(editor, "destroy", G_CALLBACK(+[](GtkWidget *widget, gpointer) {
		auto &state = idleState(widget);
		state.destroyed = true;
		state.cancel();
	}), nullptr);
	g_signal_connect_object(input, "commit", G_CALLBACK(+[](GtkIMContext *, const gchar *text, GtkWidget *widget) {
		if (*text)
			scheduleIdle(idleState(widget));
	}), editor, G_CONNECT_AFTER);
	g_signal_connect_object(input, "preedit-start", G_CALLBACK(+[](GtkIMContext *, GtkWidget *widget) {
		auto &state = idleState(widget);
		state.composing = true;
		state.cancel();
	}), editor, G_CONNECT_AFTER);
	g_signal_connect_object(input, "preedit-end", G_CALLBACK(+[](GtkIMContext *, GtkWidget *widget) {
		idleState(widget).composing = false;
	}), editor, G_CONNECT_AFTER);
}

#endif
