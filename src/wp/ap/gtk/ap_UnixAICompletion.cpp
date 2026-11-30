/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#ifdef ENABLE_AI_COMPLETION

#include "ap_UnixAICompletion.h"

#include <algorithm>
#include <memory>
#include <string>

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
constexpr UT_uint32 contextLimit = 1000;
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
	if (!block || point <= block->getPosition())
		return {};

	UT_GrowBuf buffer;
	const auto offset = point - block->getPosition();
	if (!block->getBlockBuf(&buffer) || offset > buffer.getLength())
		return {};

	// Completion is only offered at the end of a word or before a separator.
	if (offset < buffer.getLength() && isWordCharacter(*buffer.getPointer(offset)))
		return {};

	const auto minimum = offset - std::min(offset, contextLimit);
	auto start = offset;
	while (start > minimum && *buffer.getPointer(start - 1) != 0)
		--start;

	Context result;
	for (auto i = start; i < offset; ++i)
	{
		const auto character = *buffer.getPointer(i);
		if (g_unichar_validate(character))
		{
			gchar utf8[6];
			const auto length = g_unichar_to_utf8(character, utf8);
			result.text.append(utf8, length);
		}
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

std::string makePayload(const Request &request)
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
	json_builder_add_string_value(builder, request.context.text.c_str());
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

	const auto payload = makePayload(request);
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

	curl_easy_setopt(curl.get(), CURLOPT_URL, "https://api.openai.com/v1/chat/completions");
	curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, withContentType);
	curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, payload.c_str());
	curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, collectResponse);
	curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &response);
	curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT, 5L);
	curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, 15L);
	curl_easy_setopt(curl.get(), CURLOPT_NOPROGRESS, 0L);
	curl_easy_setopt(curl.get(), CURLOPT_XFERINFOFUNCTION, checkCancellation);
	curl_easy_setopt(curl.get(), CURLOPT_XFERINFODATA, cancellable);

	const auto result = curl_easy_perform(curl.get());
	long status = 0;
	curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
	if (result != CURLE_OK)
		request.error = "The OpenAI connection failed or timed out.";
	else if (status == 401 || status == 403)
		request.error = "OpenAI rejected the API credentials or model access.";
	else if (status == 429)
		request.error = "OpenAI returned a rate limit or quota error.";
	else if (status != 200)
		request.error = "OpenAI returned HTTP " + std::to_string(status) + ".";
	else
	{
		request.word = readWord(response);
		const auto &prefix = request.context.prefix;
		if (request.word.size() > prefix.size() && request.word.compare(0, prefix.size(), prefix) == 0)
		{
			request.insertion = request.word.substr(prefix.size());
			const auto &text = request.context.text;
			if (prefix.empty() && !g_unichar_isspace(g_utf8_get_char(g_utf8_prev_char(text.c_str() + text.size()))))
				request.insertion.insert(0, " ");
		}
		else
			request.error = "OpenAI did not return a usable word completion.";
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

	const auto context = readContext(*view);
	const auto *key = g_getenv("OPENAI_API_KEY");
	const auto *model = g_getenv("ABIWORD_OPENAI_MODEL");
	const char *message = nullptr;
	if (context.text.empty())
		message = "Place the cursor after some text, at the end of a word or after a space.";
	else if (!key || !*key || std::string(key).find_first_of(" \t\r\n") != std::string::npos)
		message = "Set OPENAI_API_KEY before launching AbiWord to use AI word completion.";
	else
	{
		static const auto curlStatus = curl_global_init(CURL_GLOBAL_DEFAULT);
		if (curlStatus != CURLE_OK)
			message = "Could not initialize the OpenAI connection.";
	}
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
	gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog), "%s", "Requesting a word from OpenAI…");
	gtk_dialog_add_button(GTK_DIALOG(dialog), "_Cancel", GTK_RESPONSE_CANCEL);
	gtk_dialog_add_button(GTK_DIALOG(dialog), "_Insert", GTK_RESPONSE_ACCEPT);
	gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_CANCEL);
	gtk_dialog_set_response_sensitive(GTK_DIALOG(dialog), GTK_RESPONSE_ACCEPT, FALSE);

	auto *request = new Request;
	request->context = context;
	request->key = key;
	request->model = model && *model ? model : "gpt-4.1-mini";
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
	    view->getPoint() == point && readContext(*view).text == context.text)
		inserted = view->cmdCharInsert(request->insertion, true);

	g_object_unref(task);
	g_object_unref(cancellable);
	return answer != GTK_RESPONSE_ACCEPT || inserted;
}
#endif
