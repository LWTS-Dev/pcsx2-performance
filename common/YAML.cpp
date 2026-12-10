// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "YAML.h"

#include "Assertions.h"

#if RYML_VERSION_MAJOR > 0 || RYML_VERSION_MINOR >= 11
#include "c4/yml/error.def.hpp"
#else
#include <cstddef>
#endif

#include <csetjmp>
#include <cstdint>
#include <exception>
#include <memory>
#include <string>
#include <utility>

namespace
{
	enum class RapidYAMLFailure : std::uint8_t
	{
		Basic = 1,
		Parse = 2,
		Visit = 3
	};

	struct RapidYAMLContext
	{
		std::jmp_buf env = {};
		Error* const error;
		bool recovery_ready = false;
	};

	struct YAMLDocumentSource
	{
		ryml::csubstr text;
		ryml::csubstr name;
	};

	[[noreturn]] void FailYAML(const std::string& description)
	{
		pxFailRel(description.c_str());
		std::terminate();
	}

	void StoreYAMLError(const RapidYAMLContext* const context, std::string description)
	{
		if (context == nullptr)
			FailYAML(description);
		if (!context->recovery_ready)
			FailYAML(description);

		Error::SetString(context->error, std::move(description));
	}

#if RYML_VERSION_MAJOR > 0 || RYML_VERSION_MINOR >= 11
	[[nodiscard]] std::string FormatYAMLError(const ryml::csubstr msg, const ryml::ErrorDataBasic& errdata)
	{
		std::string description;
		const auto callback = [&description](const ryml::csubstr part) {
			description.append(part.str, part.len);
		};
		ryml::err_basic_format(callback, msg, errdata);
		return description;
	}

	[[nodiscard]] std::string FormatYAMLError(const ryml::csubstr msg, const ryml::ErrorDataParse& errdata)
	{
		std::string description;
		const auto callback = [&description](const ryml::csubstr part) {
			description.append(part.str, part.len);
		};
		ryml::err_parse_format(callback, msg, errdata);
		return description;
	}

	[[nodiscard]] std::string FormatYAMLError(const ryml::csubstr msg, const ryml::ErrorDataVisit& errdata)
	{
		std::string description;
		const auto callback = [&description](const ryml::csubstr part) {
			description.append(part.str, part.len);
		};
		ryml::err_visit_format(callback, msg, errdata);
		return description;
	}
#endif

	[[nodiscard]] ryml::Callbacks MakeYAMLCallbacks(RapidYAMLContext* const context)
	{
		ryml::Callbacks callbacks;
#if RYML_VERSION_MAJOR > 0 || RYML_VERSION_MINOR >= 11
		callbacks.set_user_data(context);
		callbacks.set_error_basic([](const ryml::csubstr msg, const ryml::ErrorDataBasic& errdata, void* const user_data) {
			RapidYAMLContext* const context = static_cast<RapidYAMLContext*>(user_data);
			StoreYAMLError(context, FormatYAMLError(msg, errdata));
			std::longjmp(context->env, static_cast<int>(RapidYAMLFailure::Basic));
		});
		callbacks.set_error_parse([](const ryml::csubstr msg, const ryml::ErrorDataParse& errdata, void* const user_data) {
			RapidYAMLContext* const context = static_cast<RapidYAMLContext*>(user_data);
			StoreYAMLError(context, FormatYAMLError(msg, errdata));
			std::longjmp(context->env, static_cast<int>(RapidYAMLFailure::Parse));
		});
		callbacks.set_error_visit([](const ryml::csubstr msg, const ryml::ErrorDataVisit& errdata, void* const user_data) {
			RapidYAMLContext* const context = static_cast<RapidYAMLContext*>(user_data);
			StoreYAMLError(context, FormatYAMLError(msg, errdata));
			std::longjmp(context->env, static_cast<int>(RapidYAMLFailure::Visit));
		});
#else
		callbacks.m_user_data = context;
		callbacks.m_error = [](const char* const msg, const std::size_t msg_len, ryml::Location, void* const user_data) {
			RapidYAMLContext* const context = static_cast<RapidYAMLContext*>(user_data);
			StoreYAMLError(context, std::string(msg, msg_len));
			std::longjmp(context->env, static_cast<int>(RapidYAMLFailure::Basic));
		};
#endif
		return callbacks;
	}

	struct RapidYAMLParseState
	{
		RapidYAMLContext context;
		ryml::Callbacks callbacks;
		ryml::EventHandlerTree event_handler;
		ryml::Parser parser;
		ryml::Tree tree;

		explicit RapidYAMLParseState(Error* const error)
			: context{.error = error}
			, callbacks(MakeYAMLCallbacks(&context))
			, event_handler(callbacks)
			, parser(&event_handler)
			, tree(callbacks)
		{
		}

		RapidYAMLParseState(const RapidYAMLParseState&) = delete;
		RapidYAMLParseState(RapidYAMLParseState&&) = delete;
		RapidYAMLParseState& operator=(const RapidYAMLParseState&) = delete;
		RapidYAMLParseState& operator=(RapidYAMLParseState&&) = delete;
	};

	[[nodiscard]] std::optional<ryml::Tree> ParseYAMLDocument(const YAMLDocumentSource& source, Error* const error, const bool resolve_anchors)
	{
		const std::unique_ptr<RapidYAMLParseState> state = std::make_unique<RapidYAMLParseState>(error);
		if (setjmp(state->context.env) != 0)
		{
			state->context.recovery_ready = false;
			return std::nullopt;
		}

		state->context.recovery_ready = true;
		ryml::parse_in_arena(&state->parser, source.name, source.text, &state->tree);
		if (resolve_anchors)
			state->tree.resolve();

#if RYML_VERSION_MAJOR > 0 || RYML_VERSION_MINOR >= 11
		state->callbacks.set_user_data(nullptr);
#else
		state->callbacks.m_user_data = nullptr;
#endif
		state->tree.callbacks(state->callbacks);
		state->context.recovery_ready = false;
		return std::move(state->tree);
	}
} // namespace

std::optional<ryml::Tree> ParseYAMLFromString(const ryml::csubstr yaml, const ryml::csubstr file_name, Error* const error, const bool resolve_anchors)
{
	return ParseYAMLDocument(YAMLDocumentSource{.text = yaml, .name = file_name}, error, resolve_anchors);
}
