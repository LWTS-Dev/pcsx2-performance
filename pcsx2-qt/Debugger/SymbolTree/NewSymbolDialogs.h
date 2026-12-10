// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include <QtWidgets/QDialog>

#include <ccc/ast.h>

#include "DebugTools/DebugInterface.h"
#include "ui_NewSymbolDialog.h"

// Base class for symbol creation dialogs.
class NewSymbolDialog : public QDialog
{
	Q_OBJECT

public:
	// Used to apply default settings.
	void setName(const QString& name);
	void setAddress(u32 address);
	void setCustomSize(u32 size);

protected:
	struct Options
	{
		u32 flags;
		u32 alignment;
	};

	explicit NewSymbolDialog(Options options, DebugInterface& cpu, QWidget* parent = nullptr);

	enum Flags : u8
	{
		GLOBAL_STORAGE = 1u << 0u,
		REGISTER_STORAGE = 1u << 1u,
		STACK_STORAGE = 1u << 2u,
		SIZE_FIELD = 1u << 3u,
		EXISTING_FUNCTIONS_FIELD = 1u << 4u,
		TYPE_FIELD = 1u << 5u,
		FUNCTION_FIELD = 1u << 6u
	};

	// Used for setting up row visibility. Keep in sync with the .ui file!
	enum Row : u8
	{
		NAME,
		ADDRESS,
		REGISTER,
		STACK_POINTER_OFFSET,
		SIZE,
		EXISTING_FUNCTIONS,
		TYPE,
		FUNCTION
	};

protected slots:
	virtual bool parseUserInput() = 0;

protected:
	virtual void createSymbol() = 0;

	void setupRegisterField();
	void setupSizeField();
	void setupFunctionField();

	void connectInputWidgets();
	void updateErrorMessage(const QString& error_message);

	enum FunctionSizeType : u8
	{
		FILL_EXISTING_FUNCTION,
		FILL_EMPTY_SPACE,
		CUSTOM_SIZE
	};

	FunctionSizeType functionSizeType() const;
	void updateSizeField();
	std::optional<u32> fillExistingFunctionSize(u32 address, const ccc::SymbolDatabase& database);
	std::optional<u32> fillEmptySpaceSize(u32 address, const ccc::SymbolDatabase& database);

	u32 storageType() const;
	void onStorageTabChanged(int index);

	std::string parseName(QString& error_message);
	u32 parseAddress(QString& error_message);

	DebugInterface& m_cpu;
	Ui::NewSymbolDialog m_ui;

	u32 m_alignment;
	std::vector<ccc::FunctionHandle> m_functions;
};

class NewFunctionDialog : public NewSymbolDialog
{
	Q_OBJECT

public:
	NewFunctionDialog(DebugInterface& cpu, QWidget* parent = nullptr);

protected:
	bool parseUserInput() override;
	void createSymbol() override;

	std::string m_name;
	u32 m_address = 0;
	u32 m_size = 0;
	ccc::FunctionHandle m_existing_function;
	u32 m_new_existing_function_size = 0;
};

class NewGlobalVariableDialog : public NewSymbolDialog
{
	Q_OBJECT

public:
	NewGlobalVariableDialog(DebugInterface& cpu, QWidget* parent = nullptr);

protected:
	bool parseUserInput() override;
	void createSymbol() override;

	std::string m_name;
	u32 m_address;
	std::unique_ptr<ccc::ast::Node> m_type;
};

class NewLocalVariableDialog : public NewSymbolDialog
{
	Q_OBJECT

public:
	NewLocalVariableDialog(DebugInterface& cpu, QWidget* parent = nullptr);

protected:
	bool parseUserInput() override;
	void createSymbol() override;

	std::string m_name;
	std::variant<ccc::GlobalStorage, ccc::RegisterStorage, ccc::StackStorage> m_storage;
	u32 m_address = 0;
	std::unique_ptr<ccc::ast::Node> m_type;
	ccc::FunctionHandle m_function;
};

class NewParameterVariableDialog : public NewSymbolDialog
{
	Q_OBJECT

public:
	NewParameterVariableDialog(DebugInterface& cpu, QWidget* parent = nullptr);

protected:
	bool parseUserInput() override;
	void createSymbol() override;

	std::string m_name;
	std::variant<ccc::RegisterStorage, ccc::StackStorage> m_storage;
	std::unique_ptr<ccc::ast::Node> m_type;
	ccc::FunctionHandle m_function;
};
