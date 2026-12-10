// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "TypeString.h"

#include <QtCore/QCoreApplication>

#include <charconv>
#include <limits>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

#include "common/Pcsx2Types.h"

std::unique_ptr<ccc::ast::Node> stringToType(std::string_view string, const ccc::SymbolDatabase& database, QString& error_out)
{
	if (string.empty())
		return nullptr;

	size_t i = string.size();

	// Parse array subscripts and pointer characters.
	std::vector<s32> components;
	for (; i > 0; i--)
	{
		if (string[i - 1] == '*' || string[i - 1] == '&')
		{
			components.emplace_back(-static_cast<s32>(string[i - 1]));
			continue;
		}

		if (string[i - 1] != ']' || i < 2)
			break;

		size_t j = i - 1;
		for (; j > 0; j--)
			if (string[j - 1] < '0' || string[j - 1] > '9')
				break;

		if (j == 0)
			break;
		if (string[j - 1] != '[')
			break;

		s32 element_count = 0;
		const char* const digits_begin = string.data() + j;
		const char* const digits_end = string.data() + i - 1;
		if (digits_begin != digits_end)
		{
			const std::from_chars_result conversion = std::from_chars(digits_begin, digits_end, element_count);
			if (conversion.ec != std::errc{} || conversion.ptr != digits_end)
			{
				error_out = QCoreApplication::translate("TypeString", "Invalid array subscript.");
				return nullptr;
			}
		}
		if (element_count < 0 || element_count > 1024 * 1024)
		{
			error_out = QCoreApplication::translate("TypeString", "Invalid array subscript.");
			return nullptr;
		}

		components.emplace_back(element_count);

		i = j;
	}

	// Lookup the type.
	const std::string type_name_string(string.substr(0, i));
	if (type_name_string.empty())
	{
		error_out = QCoreApplication::translate("TypeString", "No type name provided.");
		return nullptr;
	}

	const ccc::DataTypeHandle handle = database.data_types.first_handle_from_name(type_name_string);
	const ccc::DataType* data_type = database.data_types.symbol_from_handle(handle);
	if (!data_type || !data_type->type())
	{
		error_out = QCoreApplication::translate("TypeString", "Type '%1' not found.").arg(QString::fromStdString(type_name_string));
		return nullptr;
	}

	std::unique_ptr<ccc::ast::Node> result;

	// Create the AST.
	std::unique_ptr<ccc::ast::TypeName> type_name = std::make_unique<ccc::ast::TypeName>();
	type_name->size_bytes = data_type->type()->size_bytes;
	type_name->data_type_handle = data_type->handle();
	type_name->source = ccc::ast::TypeNameSource::REFERENCE;
	result = std::move(type_name);

	for (i = components.size(); i > 0; i--)
	{
		if (components[i - 1] < 0)
		{
			const s32 pointer_character = -components[i - 1];

			std::unique_ptr<ccc::ast::PointerOrReference> pointer_or_reference = std::make_unique<ccc::ast::PointerOrReference>();
			pointer_or_reference->size_bytes = 4;
			pointer_or_reference->is_pointer = pointer_character == '*';
			pointer_or_reference->value_type = std::move(result);
			result = std::move(pointer_or_reference);
		}
		else
		{
			const s32 element_count = components[i - 1];
			const s64 size_bytes = static_cast<s64>(element_count) * static_cast<s64>(result->size_bytes);
			if (size_bytes < std::numeric_limits<s32>::min() || size_bytes > std::numeric_limits<s32>::max())
			{
				error_out = QCoreApplication::translate("TypeString", "Array size is out of range.");
				return nullptr;
			}

			std::unique_ptr<ccc::ast::Array> array = std::make_unique<ccc::ast::Array>();
			array->size_bytes = static_cast<s32>(size_bytes);
			array->element_type = std::move(result);
			array->element_count = element_count;
			result = std::move(array);
		}
	}

	return result;
}

QString typeToString(const ccc::ast::Node* type, const ccc::SymbolDatabase& database)
{
	QString suffix;

	// Traverse through arrays, pointers and references, and build a string
	// to be appended to the end of the type name.
	bool done_finding_arrays_pointers = false;
	while (!done_finding_arrays_pointers)
	{
		if (!type)
			return QString();
		switch (type->descriptor)
		{
			case ccc::ast::ARRAY:
			{
				const ccc::ast::Array& array = type->as<ccc::ast::Array>();
				suffix.prepend(QString("[%1]").arg(array.element_count));
				type = array.element_type.get();
				break;
			}
			case ccc::ast::POINTER_OR_REFERENCE:
			{
				const ccc::ast::PointerOrReference& pointer_or_reference = type->as<ccc::ast::PointerOrReference>();
				suffix.prepend(pointer_or_reference.is_pointer ? '*' : '&');
				type = pointer_or_reference.value_type.get();
				break;
			}
			default:
			{
				done_finding_arrays_pointers = true;
				break;
			}
		}
	}

	// Determine the actual type name, or at the very least the node type.
	QString name;
	switch (type->descriptor)
	{
		case ccc::ast::BUILTIN:
		{
			const ccc::ast::BuiltIn& built_in = type->as<ccc::ast::BuiltIn>();
			name = ccc::ast::builtin_class_to_string(built_in.bclass);
			break;
		}
		case ccc::ast::TYPE_NAME:
		{
			const ccc::ast::TypeName& type_name = type->as<ccc::ast::TypeName>();
			const ccc::DataType* data_type = database.data_types.symbol_from_handle(type_name.data_type_handle);
			if (data_type)
			{
				name = QString::fromStdString(data_type->name());
			}
			break;
		}
		default:
		{
			name = ccc::ast::node_type_to_string(*type);
		}
	}

	return name + suffix;
}
