/**************************************************************************/
/*  gdscript_ir_recorder.h                                                */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/

#pragma once

#ifdef TOOLS_ENABLED

#include "gdscript_codegen.h"
#include "gdscript_parser.h"

#include "core/variant/array.h"
#include "core/variant/dictionary.h"

// 2dog: wraps GDScriptByteCodeGenerator during --extract-gdscript-ir to record
// resolved class shapes and codegen ops into a versioned JSON IR file.
class GDScriptIRRecorder : public GDScriptCodeGenerator {
	GDScriptCodeGenerator *inner = nullptr;
	GDScript *current_script = nullptr;
	String current_script_key;
	Dictionary fn_record;
	Array params;
	Array locals;
	Array local_constants;
	Array constants;
	Array temporaries;
	Array ops;
	HashMap<uint32_t, bool> recorded_constants;
	bool in_parameters = false;

	void _push_op(const char *p_op, const Dictionary &p_fields = Dictionary());

public:
	explicit GDScriptIRRecorder(GDScriptCodeGenerator *p_inner);
	~GDScriptIRRecorder() override;

	static bool is_recording();
	void begin_assert() { _push_op("begin_assert"); }
	void set_vararg() { fn_record["vararg"] = true; }
	static GDScriptCodeGenerator *create_generator();
	static void begin_class_compilation(GDScript *p_script);
	static void record_class_metadata(GDScript *p_script, const GDScriptParser::ClassNode *p_class, const GDScriptParser *p_parser);
	static Error extract_project_to_file(const String &p_output_path);

	uint32_t add_parameter(const StringName &p_name, bool p_is_optional, const GDScriptDataType &p_type) override;
	uint32_t add_local(const StringName &p_name, const GDScriptDataType &p_type) override;
	uint32_t add_local_constant(const StringName &p_name, const Variant &p_constant) override;
	uint32_t add_or_get_constant(const Variant &p_constant) override;
	uint32_t add_or_get_name(const StringName &p_name) override;
	uint32_t add_temporary(const GDScriptDataType &p_type) override;
	void pop_temporary() override;
	void clear_temporaries() override;
	void clear_address(const Address &p_address) override;
	bool is_local_dirty(const Address &p_address) const override;

	void start_parameters() override;
	void end_parameters() override;

	void start_block() override;
	void end_block() override;

	void write_start(GDScript *p_script, const StringName &p_function_name, bool p_static, Variant p_rpc_config, const GDScriptDataType &p_return_type) override;
	GDScriptFunction *write_end() override;

#ifdef DEBUG_ENABLED
	void set_signature(const String &p_signature) override;
#endif
	void set_initial_line(int p_line) override;

	void write_type_adjust(const Address &p_target, Variant::Type p_new_type) override;
	void write_unary_operator(const Address &p_target, Variant::Operator p_operator, const Address &p_left_operand) override;
	void write_binary_operator(const Address &p_target, Variant::Operator p_operator, const Address &p_left_operand, const Address &p_right_operand) override;
	void write_type_test(const Address &p_target, const Address &p_source, const GDScriptDataType &p_type) override;
	void write_and_left_operand(const Address &p_left_operand) override;
	void write_and_right_operand(const Address &p_right_operand) override;
	void write_end_and(const Address &p_target) override;
	void write_or_left_operand(const Address &p_left_operand) override;
	void write_or_right_operand(const Address &p_right_operand) override;
	void write_end_or(const Address &p_target) override;
	void write_start_ternary(const Address &p_target) override;
	void write_ternary_condition(const Address &p_condition) override;
	void write_ternary_true_expr(const Address &p_expr) override;
	void write_ternary_false_expr(const Address &p_expr) override;
	void write_end_ternary() override;
	void write_set(const Address &p_target, const Address &p_index, const Address &p_source) override;
	void write_get(const Address &p_target, const Address &p_index, const Address &p_source) override;
	void write_set_named(const Address &p_target, const StringName &p_name, const Address &p_source) override;
	void write_get_named(const Address &p_target, const StringName &p_name, const Address &p_source) override;
	void write_set_member(const Address &p_value, const StringName &p_name) override;
	void write_get_member(const Address &p_target, const StringName &p_name) override;
	void write_set_static_variable(const Address &p_value, const Address &p_class, int p_index) override;
	void write_get_static_variable(const Address &p_target, const Address &p_class, int p_index) override;
	void write_assign(const Address &p_target, const Address &p_source) override;
	void write_assign_with_conversion(const Address &p_target, const Address &p_source) override;
	void write_assign_null(const Address &p_target) override;
	void write_assign_true(const Address &p_target) override;
	void write_assign_false(const Address &p_target) override;
	void write_assign_default_parameter(const Address &dst, const Address &src, bool p_use_conversion) override;
	void write_store_global(const Address &p_dst, int p_global_index) override;
	void write_store_named_global(const Address &p_dst, const StringName &p_global) override;
	void write_cast(const Address &p_target, const Address &p_source, const GDScriptDataType &p_type) override;
	void write_call(const Address &p_target, const Address &p_base, const StringName &p_function_name, const Vector<Address> &p_arguments) override;
	void write_super_call(const Address &p_target, const StringName &p_function_name, const Vector<Address> &p_arguments) override;
	void write_call_async(const Address &p_target, const Address &p_base, const StringName &p_function_name, const Vector<Address> &p_arguments) override;
	void write_call_utility(const Address &p_target, const StringName &p_function, const Vector<Address> &p_arguments) override;
	void write_call_gdscript_utility(const Address &p_target, const StringName &p_function, const Vector<Address> &p_arguments) override;
	void write_call_builtin_type(const Address &p_target, const Address &p_base, Variant::Type p_type, const StringName &p_method, const Vector<Address> &p_arguments) override;
	void write_call_builtin_type_static(const Address &p_target, Variant::Type p_type, const StringName &p_method, const Vector<Address> &p_arguments) override;
	void write_call_native_static(const Address &p_target, const StringName &p_class, const StringName &p_method, const Vector<Address> &p_arguments) override;
	void write_call_native_static_validated(const Address &p_target, const MethodBind *p_method, const Vector<Address> &p_arguments) override;
	void write_call_method_bind(const Address &p_target, const Address &p_base, const MethodBind *p_method, const Vector<Address> &p_arguments) override;
	void write_call_method_bind_validated(const Address &p_target, const Address &p_base, const MethodBind *p_method, const Vector<Address> &p_arguments) override;
	void write_call_self(const Address &p_target, const StringName &p_function_name, const Vector<Address> &p_arguments) override;
	void write_call_self_async(const Address &p_target, const StringName &p_function_name, const Vector<Address> &p_arguments) override;
	void write_lambda(const Address &p_target, GDScriptFunction *p_function, const Vector<Address> &p_captures, bool p_use_self) override;
	void write_construct(const Address &p_target, Variant::Type p_type, const Vector<Address> &p_arguments) override;
	void write_construct_array(const Address &p_target, const Vector<Address> &p_arguments) override;
	void write_construct_typed_array(const Address &p_target, const GDScriptDataType &p_element_type, const Vector<Address> &p_arguments) override;
	void write_construct_dictionary(const Address &p_target, const Vector<Address> &p_arguments) override;
	void write_construct_typed_dictionary(const Address &p_target, const GDScriptDataType &p_key_type, const GDScriptDataType &p_value_type, const Vector<Address> &p_arguments) override;
	void write_await(const Address &p_target, const Address &p_operand) override;
	void write_if(const Address &p_condition) override;
	void write_else() override;
	void write_endif() override;
	void write_jump_if_shared(const Address &p_value) override;
	void write_end_jump_if_shared() override;
	void start_for(const GDScriptDataType &p_iterator_type, const GDScriptDataType &p_list_type, bool p_is_range) override;
	void write_for_list_assignment(const Address &p_list) override;
	void write_for_range_assignment(const Address &p_from, const Address &p_to, const Address &p_step) override;
	void write_for(const Address &p_variable, bool p_use_conversion, bool p_is_range) override;
	void write_endfor(bool p_is_range) override;
	void start_while_condition() override;
	void write_while(const Address &p_condition) override;
	void write_endwhile() override;
	void write_break() override;
	void write_continue() override;
	void write_breakpoint() override;
	void write_newline(int p_line) override;
	void write_return(const Address &p_return_value, bool p_use_conversion) override;
	void write_assert(const Address &p_test, const Address &p_message) override;
};

#endif // TOOLS_ENABLED
