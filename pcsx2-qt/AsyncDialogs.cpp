// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "AsyncDialogs.h"

#include "common/Assertions.h"

#include <QtWidgets/QPushButton>

#include <optional>
#include <utility>

namespace
{
	struct TextInputOptions
	{
		const QString& title;
		const QString& label;
		const QLineEdit::EchoMode echo;
		const QString& text;
		const Qt::WindowFlags flags;
		const Qt::InputMethodHints input_method_hints;
	};

	struct MultiLineInputOptions
	{
		const QString& title;
		const QString& label;
		const QString& text;
		const Qt::WindowFlags flags;
		const Qt::InputMethodHints input_method_hints;
	};

	struct ItemInputOptions
	{
		const QString& title;
		const QString& label;
		const QStringList& items;
		const int current;
		const bool editable;
		const Qt::WindowFlags flags;
		const Qt::InputMethodHints input_method_hints;
	};

	struct IntInputOptions
	{
		const QString& title;
		const QString& label;
		const int value;
		const int min_value;
		const int max_value;
		const int step;
		const Qt::WindowFlags flags;
	};

	struct DoubleInputOptions
	{
		const QString& title;
		const QString& label;
		const double value;
		const double min_value;
		const double max_value;
		const int decimals;
		const Qt::WindowFlags flags;
		const double step;
	};
} // namespace

template <typename Value>
static std::function<void(std::optional<Value>)> wrapValueCallback(std::function<void(Value)> callback)
{
	if (!callback)
		return {};

	return [callback = std::move(callback)](std::optional<Value> input) {
		if (input.has_value())
			callback(std::move(*input));
	};
}

static void openTextInput(
	QWidget* parent,
	const TextInputOptions& options,
	std::function<void(std::optional<QString>)> callback)
{
	QInputDialog* dialog = new QInputDialog(parent, options.flags);
	dialog->setWindowTitle(options.title);
	dialog->setLabelText(options.label);
	dialog->setTextValue(options.text);
	dialog->setTextEchoMode(options.echo);
	dialog->setInputMethodHints(options.input_method_hints);
	dialog->setAttribute(Qt::WA_DeleteOnClose);

	if (callback)
	{
		QObject::connect(dialog, &QDialog::finished, [dialog, callback = std::move(callback)](int result) {
			callback(result ? std::make_optional<QString>(dialog->textValue()) : std::nullopt);
		});
	}

	dialog->open();
}

void AsyncDialogs::getText(
	QWidget* parent,
	const QString& title,
	const QString& label,
	const QString& text,
	std::function<void(QString)> value_callback)
{
	const TextInputOptions options{
		.title = title,
		.label = label,
		.echo = QLineEdit::Normal,
		.text = text,
		.flags = {},
		.input_method_hints = Qt::ImhNone,
	};
	openTextInput(parent, options, wrapValueCallback(std::move(value_callback)));
}

static void openMultiLineInput(
	QWidget* parent,
	const MultiLineInputOptions& options,
	std::function<void(std::optional<QString>)> callback)
{
	QInputDialog* dialog = new QInputDialog(parent, options.flags);
	dialog->setOptions(QInputDialog::UsePlainTextEditForTextInput);
	dialog->setWindowTitle(options.title);
	dialog->setLabelText(options.label);
	dialog->setTextValue(options.text);
	dialog->setInputMethodHints(options.input_method_hints);
	dialog->setAttribute(Qt::WA_DeleteOnClose);

	if (callback)
	{
		QObject::connect(dialog, &QDialog::finished, [dialog, callback = std::move(callback)](int result) {
			callback(result ? std::make_optional<QString>(dialog->textValue()) : std::nullopt);
		});
	}

	dialog->open();
}

void AsyncDialogs::getMultiLineText(
	QWidget* parent,
	const QString& title,
	const QString& label,
	const QString& text,
	std::function<void(QString)> value_callback)
{
	const MultiLineInputOptions options{
		.title = title,
		.label = label,
		.text = text,
		.flags = {},
		.input_method_hints = Qt::ImhNone,
	};
	openMultiLineInput(parent, options, wrapValueCallback(std::move(value_callback)));
}

static void openItemInput(
	QWidget* parent,
	const ItemInputOptions& options,
	std::function<void(std::optional<QString>)> callback)
{
	const QString text(options.items.value(options.current));

	QInputDialog* dialog = new QInputDialog(parent, options.flags);
	dialog->setWindowTitle(options.title);
	dialog->setLabelText(options.label);
	dialog->setComboBoxItems(options.items);
	dialog->setTextValue(text);
	dialog->setComboBoxEditable(options.editable);
	dialog->setInputMethodHints(options.input_method_hints);
	dialog->setAttribute(Qt::WA_DeleteOnClose);

	if (callback)
	{
		QObject::connect(dialog, &QDialog::finished, [dialog, callback = std::move(callback)](int result) {
			callback(result ? std::make_optional<QString>(dialog->textValue()) : std::nullopt);
		});
	}

	dialog->open();
}

void AsyncDialogs::getItem(
	QWidget* parent,
	const QString& title,
	const QString& label,
	const QStringList& items,
	int current,
	std::function<void(QString)> value_callback)
{
	const ItemInputOptions options{
		.title = title,
		.label = label,
		.items = items,
		.current = current,
		.editable = true,
		.flags = {},
		.input_method_hints = Qt::ImhNone,
	};
	openItemInput(parent, options, wrapValueCallback(std::move(value_callback)));
}

static void openIntInput(
	QWidget* parent,
	const IntInputOptions& options,
	std::function<void(std::optional<int>)> callback)
{
	QInputDialog* dialog = new QInputDialog(parent, options.flags);
	dialog->setWindowTitle(options.title);
	dialog->setLabelText(options.label);
	dialog->setIntRange(options.min_value, options.max_value);
	dialog->setIntValue(options.value);
	dialog->setIntStep(options.step);
	dialog->setAttribute(Qt::WA_DeleteOnClose);

	if (callback)
	{
		QObject::connect(dialog, &QDialog::finished, [dialog, callback = std::move(callback)](int result) {
			callback(result ? std::make_optional<int>(dialog->intValue()) : std::nullopt);
		});
	}

	dialog->open();
}

void AsyncDialogs::getInt(
	QWidget* parent,
	const QString& title,
	const QString& label,
	int value,
	std::function<void(int)> value_callback)
{
	const IntInputOptions options{
		.title = title,
		.label = label,
		.value = value,
		.min_value = -2147483647,
		.max_value = 2147483647,
		.step = 1,
		.flags = {},
	};
	openIntInput(parent, options, wrapValueCallback(std::move(value_callback)));
}

static void openDoubleInput(
	QWidget* parent,
	const DoubleInputOptions& options,
	std::function<void(std::optional<double>)> callback)
{
	QInputDialog* dialog = new QInputDialog(parent, options.flags);
	dialog->setWindowTitle(options.title);
	dialog->setLabelText(options.label);
	dialog->setDoubleDecimals(options.decimals);
	dialog->setDoubleRange(options.min_value, options.max_value);
	dialog->setDoubleValue(options.value);
	dialog->setDoubleStep(options.step);
	dialog->setAttribute(Qt::WA_DeleteOnClose);

	if (callback)
	{
		QObject::connect(dialog, &QDialog::finished, [dialog, callback = std::move(callback)](int result) {
			callback(result ? std::make_optional<double>(dialog->doubleValue()) : std::nullopt);
		});
	}

	dialog->open();
}

void AsyncDialogs::getDouble(
	QWidget* parent,
	const QString& title,
	const QString& label,
	double value,
	std::function<void(double)> callback)
{
	const DoubleInputOptions options{
		.title = title,
		.label = label,
		.value = value,
		.min_value = -2147483647,
		.max_value = 2147483647,
		.decimals = 1,
		.flags = {},
		.step = 1,
	};
	openDoubleInput(parent, options, wrapValueCallback(std::move(callback)));
}

// Based on the QMessageBoxPrivate::showNewMessageBox function from Qt Widgets.
static void openAsyncMessageBox(QWidget* parent,
	QMessageBox::Icon icon,
	const QString& title,
	const QString& text,
	QMessageBox::StandardButtons buttons,
	QMessageBox::StandardButton default_button,
	std::function<void(QMessageBox::StandardButton)> callback)
{
	// Don't support the fallback for Qt 4.
	pxAssert(!(default_button && !(buttons & default_button)));

	QMessageBox* message_box = new QMessageBox(icon, title, text, QMessageBox::NoButton, parent);
	message_box->setAttribute(Qt::WA_DeleteOnClose);

	const QDialogButtonBox* button_box = message_box->findChild<QDialogButtonBox*>();
	pxAssert(button_box);

	u32 mask = QMessageBox::FirstButton;
	while (mask <= QMessageBox::LastButton)
	{
		const QMessageBox::StandardButton standard_button =
			static_cast<QMessageBox::StandardButton>(static_cast<u32>(buttons) & mask);

		mask <<= 1u;

		if (standard_button == QMessageBox::NoButton)
			continue;

		QPushButton* button = message_box->addButton(standard_button);

		if (message_box->defaultButton())
			continue;

		if ((default_button == QMessageBox::NoButton &&
				button_box->buttonRole(button) == QDialogButtonBox::AcceptRole) ||
			(default_button != QMessageBox::NoButton &&
				standard_button == default_button))
			message_box->setDefaultButton(button);
	}

	if (callback)
	{
		QObject::connect(message_box, &QMessageBox::finished, [message_box, callback = std::move(callback)](int result) {
			callback(message_box->standardButton(message_box->clickedButton()));
		});
	}

	message_box->open();
}

void AsyncDialogs::information(
	QWidget* parent,
	const QString& title,
	const QString& text,
	std::function<void(QMessageBox::StandardButton)> callback)
{
	information(parent, title, text, QMessageBox::Ok, QMessageBox::NoButton, std::move(callback));
}

void AsyncDialogs::information(
	QWidget* parent,
	const QString& title,
	const QString& text,
	QMessageBox::StandardButtons buttons,
	QMessageBox::StandardButton default_button,
	std::function<void(QMessageBox::StandardButton)> callback)
{
	openAsyncMessageBox(parent, QMessageBox::Information, title, text, buttons, default_button, std::move(callback));
}

void AsyncDialogs::question(
	QWidget* parent,
	const QString& title,
	const QString& text,
	std::function<void()> yes_callback)
{
	std::function<void(QMessageBox::StandardButton)> callback;
	if (yes_callback)
	{
		callback = [yes_callback = std::move(yes_callback)](QMessageBox::StandardButton result) {
			if (result == QMessageBox::Yes)
				yes_callback();
		};
	}

	const QMessageBox::StandardButtons buttons(QMessageBox::Yes | QMessageBox::No);
	question(parent, title, text, buttons, QMessageBox::NoButton, std::move(callback));
}

void AsyncDialogs::question(
	QWidget* parent,
	const QString& title,
	const QString& text,
	QMessageBox::StandardButtons buttons,
	QMessageBox::StandardButton default_button,
	std::function<void(QMessageBox::StandardButton)> callback)
{
	openAsyncMessageBox(parent, QMessageBox::Question, title, text, buttons, default_button, std::move(callback));
}

void AsyncDialogs::warning(
	QWidget* parent,
	const QString& title,
	const QString& text,
	std::function<void(QMessageBox::StandardButton)> callback)
{
	warning(parent, title, text, QMessageBox::Ok, QMessageBox::NoButton, std::move(callback));
}

void AsyncDialogs::warning(
	QWidget* parent,
	const QString& title,
	const QString& text,
	QMessageBox::StandardButtons buttons,
	QMessageBox::StandardButton default_button,
	std::function<void(QMessageBox::StandardButton)> callback)
{
	openAsyncMessageBox(parent, QMessageBox::Warning, title, text, buttons, default_button, std::move(callback));
}

void AsyncDialogs::critical(
	QWidget* parent,
	const QString& title,
	const QString& text,
	std::function<void(QMessageBox::StandardButton)> callback)
{
	critical(parent, title, text, QMessageBox::Ok, QMessageBox::NoButton, std::move(callback));
}

void AsyncDialogs::critical(
	QWidget* parent,
	const QString& title,
	const QString& text,
	QMessageBox::StandardButtons buttons,
	QMessageBox::StandardButton default_button,
	std::function<void(QMessageBox::StandardButton)> callback)
{
	openAsyncMessageBox(parent, QMessageBox::Critical, title, text, buttons, default_button, std::move(callback));
}
