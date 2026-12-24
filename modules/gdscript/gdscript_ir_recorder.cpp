/**************************************************************************/
/*  gdscript_ir_recorder.cpp                                              */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/

#include "gdscript_ir_recorder.h"

#ifdef TOOLS_ENABLED

#include "gdscript.h"
#include "gdscript_byte_codegen.h"

#include "core/config/project_settings.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/json.h"
#include "core/io/resource_loader.h"
#include "core/object/method_bind.h"
#include "core/variant/variant_utility.h"
#include "core/version.h"

namespace {

struct IRSession {
	bool active = false;
	HashMap<String, Dictionary> scripts;
	HashMap<String, Array> script_functions;
	HashMap<GDScriptFunction *, int> lambda_ids;
	HashMap<GDScriptFunction *, Dictionary> lambda_records;
	int next_lambda_id = 1;
	Vector<String> script_order;

	void reset() {
		scripts.clear();
		script_functions.clear();
		lambda_ids.clear();
		lambda_records.clear();
		script_order.clear();
		next_lambda_id = 1;
	}
};

IRSession g_ir_session;

String script_key_for(const GDScript *p_script) {
	if (!p_script) {
		return "";
	}
	String fqn = p_script->get_fully_qualified_name();
	if (!fqn.is_empty()) {
		return fqn;
	}
	String p = p_script->get_path();
	if (!p.is_empty()) {
		return p;
	}
	return String(p_script->get_local_name());
}

const char *address_mode_name(GDScriptCodeGenerator::Address::AddressMode p_mode) {
	switch (p_mode) {
		case GDScriptCodeGenerator::Address::SELF:
			return "self";
		case GDScriptCodeGenerator::Address::CLASS:
			return "class";
		case GDScriptCodeGenerator::Address::MEMBER:
			return "member";
		case GDScriptCodeGenerator::Address::CONSTANT:
			return "constant";
		case GDScriptCodeGenerator::Address::LOCAL_VARIABLE:
			return "local";
		case GDScriptCodeGenerator::Address::FUNCTION_PARAMETER:
			return "param";
		case GDScriptCodeGenerator::Address::TEMPORARY:
			return "temp";
		case GDScriptCodeGenerator::Address::NIL:
		default:
			return "nil";
	}
}

Dictionary serialize_type(const GDScriptDataType &p_type) {
	Dictionary d;
	switch (p_type.kind) {
		case GDScriptDataType::VARIANT:
			d["kind"] = "variant";
			break;
		case GDScriptDataType::BUILTIN:
			d["kind"] = "builtin";
			d["builtin"] = Variant::get_type_name(p_type.builtin_type);
			break;
		case GDScriptDataType::NATIVE: {
			d["kind"] = "native";
			d["native"] = String(p_type.native_type);
			const ClassDB::APIType api = ClassDB::get_api_type(p_type.native_type);
			if (api == ClassDB::API_EXTENSION || api == ClassDB::API_EDITOR_EXTENSION) {
				d["extension"] = true;
			}
		} break;
		case GDScriptDataType::SCRIPT:
			d["kind"] = "script";
			if (p_type.script_type) {
				d["script_path"] = p_type.script_type->get_path();
				d["global_name"] = String(p_type.script_type->get_global_name());
			}
			break;
		case GDScriptDataType::GDSCRIPT:
			d["kind"] = "gdscript";
			if (const GDScript *gds = Object::cast_to<GDScript>(p_type.script_type)) {
				d["script_key"] = script_key_for(gds);
				d["script_path"] = gds->get_path();
				d["global_name"] = String(gds->get_global_name());
			} else if (p_type.script_type) {
				d["script_path"] = p_type.script_type->get_path();
				d["global_name"] = String(p_type.script_type->get_global_name());
			}
			break;
	}
	if (!p_type.container_element_types.is_empty()) {
		Array elems;
		for (int i = 0; i < p_type.container_element_types.size(); i++) {
			elems.push_back(serialize_type(p_type.container_element_types[i]));
		}
		d["elements"] = elems;
	}
	return d;
}

Dictionary serialize_address(const GDScriptCodeGenerator::Address &p_addr) {
	Dictionary d;
	d["mode"] = address_mode_name(p_addr.mode);
	d["slot"] = (int64_t)p_addr.address;
	if (p_addr.type.has_type()) {
		d["type"] = serialize_type(p_addr.type);
	}
	return d;
}

Array serialize_addresses(const Vector<GDScriptCodeGenerator::Address> &p_addrs) {
	Array arr;
	for (int i = 0; i < p_addrs.size(); i++) {
		arr.push_back(serialize_address(p_addrs[i]));
	}
	return arr;
}

Dictionary serialize_variant(const Variant &p_val, int p_depth = 0) {
	Dictionary d;
	Variant::Type t = p_val.get_type();
	d["type"] = Variant::get_type_name(t);
	if (p_depth > 8) {
		return d;
	}
	switch (t) {
		case Variant::NIL:
			break;
		case Variant::BOOL:
			d["value"] = (bool)p_val;
			break;
		case Variant::INT:
			d["value"] = (int64_t)p_val;
			break;
		case Variant::FLOAT:
			d["value"] = (double)p_val;
			break;
		case Variant::STRING:
			d["value"] = String(p_val);
			break;
		case Variant::STRING_NAME:
			d["value"] = String(StringName(p_val));
			break;
		case Variant::NODE_PATH:
			d["value"] = String(NodePath(p_val));
			break;
		case Variant::VECTOR2: {
			Vector2 v = p_val;
			Array a;
			a.push_back((double)v.x);
			a.push_back((double)v.y);
			d["value"] = a;
		} break;
		case Variant::VECTOR2I: {
			Vector2i v = p_val;
			Array a;
			a.push_back((int64_t)v.x);
			a.push_back((int64_t)v.y);
			d["value"] = a;
		} break;
		case Variant::VECTOR3: {
			Vector3 v = p_val;
			Array a;
			a.push_back((double)v.x);
			a.push_back((double)v.y);
			a.push_back((double)v.z);
			d["value"] = a;
		} break;
		case Variant::VECTOR3I: {
			Vector3i v = p_val;
			Array a;
			a.push_back((int64_t)v.x);
			a.push_back((int64_t)v.y);
			a.push_back((int64_t)v.z);
			d["value"] = a;
		} break;
		case Variant::COLOR: {
			Color c = p_val;
			Array a;
			a.push_back((double)c.r);
			a.push_back((double)c.g);
			a.push_back((double)c.b);
			a.push_back((double)c.a);
			d["value"] = a;
		} break;
		case Variant::ARRAY: {
			Array src = p_val;
			d["element_builtin"] = (int)src.get_typed_builtin();
			d["element_class"] = String(src.get_typed_class_name());
			Array dst;
			for (int i = 0; i < src.size(); i++) {
				dst.push_back(serialize_variant(src[i], p_depth + 1));
			}
			d["value"] = dst;
		} break;
		case Variant::DICTIONARY: {
			Dictionary src = p_val;
			Array pairs;
			for (const Variant *k = src.next(nullptr); k; k = src.next(k)) {
				Dictionary pair;
				pair["k"] = serialize_variant(*k, p_depth + 1);
				pair["v"] = serialize_variant(src[*k], p_depth + 1);
				pairs.push_back(pair);
			}
			d["value"] = pairs;
		} break;
		case Variant::OBJECT: {
			Object *obj = p_val.get_validated_object();
			if (!obj) {
				d["kind"] = "null";
			} else if (GDScript *gds = Object::cast_to<GDScript>(obj)) {
				d["kind"] = "gdscript";
				d["script_key"] = script_key_for(gds);
				d["script_path"] = gds->get_path();
				d["global_name"] = String(gds->get_global_name());
			} else if (GDScriptNativeClass *nc = Object::cast_to<GDScriptNativeClass>(obj)) {
				d["kind"] = "native_class";
				d["name"] = String(nc->get_name());
			} else if (Resource *res = Object::cast_to<Resource>(obj)) {
				d["kind"] = "resource";
				d["path"] = res->get_path();
				d["class"] = res->get_class();
			} else {
				d["kind"] = "object";
				d["class"] = obj->get_class();
			}
		} break;
		case Variant::CALLABLE:
			d["name"] = String(Callable(p_val).get_method());
			break;
		default:
			d["repr"] = VariantUtilityFunctions::var_to_str(p_val);
			break;
	}
	return d;
}

String find_global_name_by_index(int p_index) {
	const HashMap<StringName, int> &gmap = GDScriptLanguage::get_singleton()->get_global_map();
	for (const KeyValue<StringName, int> &E : gmap) {
		if (E.value == p_index) {
			return String(E.key);
		}
	}
	return "";
}

void collect_gd_files(const String &p_dir, Vector<String> &r_files) {
	Ref<DirAccess> dir = DirAccess::open(p_dir);
	if (dir.is_null()) {
		return;
	}
	if (dir->file_exists(".gdignore")) {
		return;
	}
	dir->list_dir_begin();
	while (true) {
		String name = dir->get_next();
		if (name.is_empty()) {
			break;
		}
		if (name == "." || name == "..") {
			continue;
		}
		if (dir->current_is_dir()) {
			if (name == ".godot" || name == ".git" || name == "bin" || name == "obj" || name.begins_with(".")) {
				continue;
			}
			collect_gd_files(p_dir.path_join(name), r_files);
		} else if (name.get_extension().to_lower() == "gd") {
			r_files.push_back(p_dir.path_join(name));
		}
	}
	dir->list_dir_end();
}

} // namespace

GDScriptIRRecorder::GDScriptIRRecorder(GDScriptCodeGenerator *p_inner) :
		inner(p_inner) {}

GDScriptIRRecorder::~GDScriptIRRecorder() {
	if (inner) {
		memdelete(inner);
		inner = nullptr;
	}
}

bool GDScriptIRRecorder::is_recording() {
	return g_ir_session.active;
}

GDScriptCodeGenerator *GDScriptIRRecorder::create_generator() {
	GDScriptByteCodeGenerator *bc = memnew(GDScriptByteCodeGenerator);
	if (g_ir_session.active) {
		return memnew(GDScriptIRRecorder(bc));
	}
	return bc;
}

void GDScriptIRRecorder::begin_class_compilation(GDScript *p_script) {
	if (!g_ir_session.active || !p_script) {
		return;
	}
	String key = script_key_for(p_script);
	if (!key.is_empty()) {
		g_ir_session.script_functions[key] = Array();
	}
}

void GDScriptIRRecorder::_push_op(const char *p_op, const Dictionary &p_fields) {
	Dictionary op = p_fields;
	op["op"] = p_op;
	ops.push_back(op);
}

uint32_t GDScriptIRRecorder::add_parameter(const StringName &p_name, bool p_is_optional, const GDScriptDataType &p_type) {
	uint32_t slot = inner->add_parameter(p_name, p_is_optional, p_type);
	Dictionary d;
	d["name"] = String(p_name);
	d["slot"] = (int64_t)slot;
	d["optional"] = p_is_optional;
	d["type"] = serialize_type(p_type);
	params.push_back(d);
	return slot;
}

uint32_t GDScriptIRRecorder::add_local(const StringName &p_name, const GDScriptDataType &p_type) {
	uint32_t slot = inner->add_local(p_name, p_type);
	Dictionary d;
	d["name"] = String(p_name);
	d["slot"] = (int64_t)slot;
	d["type"] = serialize_type(p_type);
	locals.push_back(d);
	return slot;
}

uint32_t GDScriptIRRecorder::add_local_constant(const StringName &p_name, const Variant &p_constant) {
	uint32_t slot = inner->add_local_constant(p_name, p_constant);
	Dictionary d;
	d["name"] = String(p_name);
	d["slot"] = (int64_t)slot;
	d["value"] = serialize_variant(p_constant);
	local_constants.push_back(d);
	if (!recorded_constants.has(slot)) {
		recorded_constants[slot] = true;
		Dictionary c;
		c["slot"] = (int64_t)slot;
		c["value"] = serialize_variant(p_constant);
		constants.push_back(c);
	}
	return slot;
}

uint32_t GDScriptIRRecorder::add_or_get_constant(const Variant &p_constant) {
	uint32_t slot = inner->add_or_get_constant(p_constant);
	if (!recorded_constants.has(slot)) {
		recorded_constants[slot] = true;
		Dictionary c;
		c["slot"] = (int64_t)slot;
		c["value"] = serialize_variant(p_constant);
		constants.push_back(c);
	}
	return slot;
}

uint32_t GDScriptIRRecorder::add_or_get_name(const StringName &p_name) {
	return inner->add_or_get_name(p_name);
}

uint32_t GDScriptIRRecorder::add_temporary(const GDScriptDataType &p_type) {
	uint32_t slot = inner->add_temporary(p_type);
	Dictionary d;
	d["slot"] = (int64_t)slot;
	d["type"] = serialize_type(p_type);
	temporaries.push_back(d);
	return slot;
}

void GDScriptIRRecorder::pop_temporary() {
	inner->pop_temporary();
}

void GDScriptIRRecorder::clear_temporaries() {
	inner->clear_temporaries();
}

void GDScriptIRRecorder::clear_address(const Address &p_address) {
	inner->clear_address(p_address);
	Dictionary d;
	d["addr"] = serialize_address(p_address);
	_push_op("clear_address", d);
}

bool GDScriptIRRecorder::is_local_dirty(const Address &p_address) const {
	return inner->is_local_dirty(p_address);
}

void GDScriptIRRecorder::start_parameters() {
	inner->start_parameters();
	in_parameters = true;
	_push_op("start_parameters");
}

void GDScriptIRRecorder::end_parameters() {
	inner->end_parameters();
	in_parameters = false;
	_push_op("end_parameters");
}

void GDScriptIRRecorder::start_block() {
	inner->start_block();
	_push_op("start_block");
}

void GDScriptIRRecorder::end_block() {
	inner->end_block();
	_push_op("end_block");
}

void GDScriptIRRecorder::write_start(GDScript *p_script, const StringName &p_function_name, bool p_static, Variant p_rpc_config, const GDScriptDataType &p_return_type) {
	inner->write_start(p_script, p_function_name, p_static, p_rpc_config, p_return_type);
	current_script = p_script;
	current_script_key = script_key_for(p_script);
	fn_record = Dictionary();
	fn_record["name"] = String(p_function_name);
	fn_record["is_static"] = p_static;
	fn_record["return_type"] = serialize_type(p_return_type);
}

GDScriptFunction *GDScriptIRRecorder::write_end() {
	GDScriptFunction *fn = inner->write_end();
	fn_record["params"] = params;
	fn_record["locals"] = locals;
	fn_record["local_constants"] = local_constants;
	fn_record["constants"] = constants;
	fn_record["temporaries"] = temporaries;
	fn_record["ops"] = ops;

	if (fn) {
		int lid = g_ir_session.next_lambda_id++;
		fn_record["id"] = lid;
		g_ir_session.lambda_ids[fn] = lid;
		g_ir_session.lambda_records[fn] = fn_record;
		if (!current_script_key.is_empty()) {
			Array &funcs = g_ir_session.script_functions[current_script_key];
			funcs.push_back(fn_record);
		}
	}
	return fn;
}

#ifdef DEBUG_ENABLED
void GDScriptIRRecorder::set_signature(const String &p_signature) {
	inner->set_signature(p_signature);
	fn_record["signature"] = p_signature;
}
#endif

void GDScriptIRRecorder::set_initial_line(int p_line) {
	inner->set_initial_line(p_line);
	fn_record["initial_line"] = p_line;
}

void GDScriptIRRecorder::write_type_adjust(const Address &p_target, Variant::Type p_new_type) {
	inner->write_type_adjust(p_target, p_new_type);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["new_type"] = Variant::get_type_name(p_new_type);
	_push_op("type_adjust", d);
}

void GDScriptIRRecorder::write_unary_operator(const Address &p_target, Variant::Operator p_operator, const Address &p_left_operand) {
	inner->write_unary_operator(p_target, p_operator, p_left_operand);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["operator"] = Variant::get_operator_name(p_operator);
	d["op_code"] = (int)p_operator;
	d["left"] = serialize_address(p_left_operand);
	_push_op("unary", d);
}

void GDScriptIRRecorder::write_binary_operator(const Address &p_target, Variant::Operator p_operator, const Address &p_left_operand, const Address &p_right_operand) {
	inner->write_binary_operator(p_target, p_operator, p_left_operand, p_right_operand);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["operator"] = Variant::get_operator_name(p_operator);
	d["op_code"] = (int)p_operator;
	d["left"] = serialize_address(p_left_operand);
	d["right"] = serialize_address(p_right_operand);
	_push_op("binary", d);
}

void GDScriptIRRecorder::write_type_test(const Address &p_target, const Address &p_source, const GDScriptDataType &p_type) {
	inner->write_type_test(p_target, p_source, p_type);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["source"] = serialize_address(p_source);
	d["type"] = serialize_type(p_type);
	_push_op("type_test", d);
}

void GDScriptIRRecorder::write_and_left_operand(const Address &p_left_operand) {
	inner->write_and_left_operand(p_left_operand);
	Dictionary d;
	d["left"] = serialize_address(p_left_operand);
	_push_op("and_left", d);
}

void GDScriptIRRecorder::write_and_right_operand(const Address &p_right_operand) {
	inner->write_and_right_operand(p_right_operand);
	Dictionary d;
	d["right"] = serialize_address(p_right_operand);
	_push_op("and_right", d);
}

void GDScriptIRRecorder::write_end_and(const Address &p_target) {
	inner->write_end_and(p_target);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	_push_op("end_and", d);
}

void GDScriptIRRecorder::write_or_left_operand(const Address &p_left_operand) {
	inner->write_or_left_operand(p_left_operand);
	Dictionary d;
	d["left"] = serialize_address(p_left_operand);
	_push_op("or_left", d);
}

void GDScriptIRRecorder::write_or_right_operand(const Address &p_right_operand) {
	inner->write_or_right_operand(p_right_operand);
	Dictionary d;
	d["right"] = serialize_address(p_right_operand);
	_push_op("or_right", d);
}

void GDScriptIRRecorder::write_end_or(const Address &p_target) {
	inner->write_end_or(p_target);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	_push_op("end_or", d);
}

void GDScriptIRRecorder::write_start_ternary(const Address &p_target) {
	inner->write_start_ternary(p_target);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	_push_op("start_ternary", d);
}

void GDScriptIRRecorder::write_ternary_condition(const Address &p_condition) {
	inner->write_ternary_condition(p_condition);
	Dictionary d;
	d["condition"] = serialize_address(p_condition);
	_push_op("ternary_condition", d);
}

void GDScriptIRRecorder::write_ternary_true_expr(const Address &p_expr) {
	inner->write_ternary_true_expr(p_expr);
	Dictionary d;
	d["expr"] = serialize_address(p_expr);
	_push_op("ternary_true", d);
}

void GDScriptIRRecorder::write_ternary_false_expr(const Address &p_expr) {
	inner->write_ternary_false_expr(p_expr);
	Dictionary d;
	d["expr"] = serialize_address(p_expr);
	_push_op("ternary_false", d);
}

void GDScriptIRRecorder::write_end_ternary() {
	inner->write_end_ternary();
	_push_op("end_ternary");
}

void GDScriptIRRecorder::write_set(const Address &p_target, const Address &p_index, const Address &p_source) {
	inner->write_set(p_target, p_index, p_source);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["index"] = serialize_address(p_index);
	d["source"] = serialize_address(p_source);
	_push_op("set", d);
}

void GDScriptIRRecorder::write_get(const Address &p_target, const Address &p_index, const Address &p_source) {
	inner->write_get(p_target, p_index, p_source);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["index"] = serialize_address(p_index);
	d["source"] = serialize_address(p_source);
	_push_op("get", d);
}

void GDScriptIRRecorder::write_set_named(const Address &p_target, const StringName &p_name, const Address &p_source) {
	inner->write_set_named(p_target, p_name, p_source);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["name"] = String(p_name);
	d["source"] = serialize_address(p_source);
	_push_op("set_named", d);
}

void GDScriptIRRecorder::write_get_named(const Address &p_target, const StringName &p_name, const Address &p_source) {
	inner->write_get_named(p_target, p_name, p_source);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["name"] = String(p_name);
	d["source"] = serialize_address(p_source);
	_push_op("get_named", d);
}

void GDScriptIRRecorder::write_set_member(const Address &p_value, const StringName &p_name) {
	inner->write_set_member(p_value, p_name);
	Dictionary d;
	d["value"] = serialize_address(p_value);
	d["name"] = String(p_name);
	_push_op("set_member", d);
}

void GDScriptIRRecorder::write_get_member(const Address &p_target, const StringName &p_name) {
	inner->write_get_member(p_target, p_name);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["name"] = String(p_name);
	_push_op("get_member", d);
}

void GDScriptIRRecorder::write_set_static_variable(const Address &p_value, const Address &p_class, int p_index) {
	inner->write_set_static_variable(p_value, p_class, p_index);
	Dictionary d;
	d["value"] = serialize_address(p_value);
	d["class"] = serialize_address(p_class);
	d["index"] = p_index;
	_push_op("set_static", d);
}

void GDScriptIRRecorder::write_get_static_variable(const Address &p_target, const Address &p_class, int p_index) {
	inner->write_get_static_variable(p_target, p_class, p_index);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["class"] = serialize_address(p_class);
	d["index"] = p_index;
	_push_op("get_static", d);
}

void GDScriptIRRecorder::write_assign(const Address &p_target, const Address &p_source) {
	inner->write_assign(p_target, p_source);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["source"] = serialize_address(p_source);
	_push_op("assign", d);
}

void GDScriptIRRecorder::write_assign_with_conversion(const Address &p_target, const Address &p_source) {
	inner->write_assign_with_conversion(p_target, p_source);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["source"] = serialize_address(p_source);
	_push_op("assign_conv", d);
}

void GDScriptIRRecorder::write_assign_null(const Address &p_target) {
	inner->write_assign_null(p_target);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	_push_op("assign_null", d);
}

void GDScriptIRRecorder::write_assign_true(const Address &p_target) {
	inner->write_assign_true(p_target);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	_push_op("assign_true", d);
}

void GDScriptIRRecorder::write_assign_false(const Address &p_target) {
	inner->write_assign_false(p_target);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	_push_op("assign_false", d);
}

void GDScriptIRRecorder::write_assign_default_parameter(const Address &dst, const Address &src, bool p_use_conversion) {
	inner->write_assign_default_parameter(dst, src, p_use_conversion);
	Dictionary d;
	d["target"] = serialize_address(dst);
	d["source"] = serialize_address(src);
	d["convert"] = p_use_conversion;
	_push_op("assign_default_param", d);
}

void GDScriptIRRecorder::write_store_global(const Address &p_dst, int p_global_index) {
	inner->write_store_global(p_dst, p_global_index);
	Dictionary d;
	d["target"] = serialize_address(p_dst);
	d["global_index"] = p_global_index;
	d["global_name"] = find_global_name_by_index(p_global_index);
	_push_op("store_global", d);
}

void GDScriptIRRecorder::write_store_named_global(const Address &p_dst, const StringName &p_global) {
	inner->write_store_named_global(p_dst, p_global);
	Dictionary d;
	d["target"] = serialize_address(p_dst);
	d["global_name"] = String(p_global);
	_push_op("store_named_global", d);
}

void GDScriptIRRecorder::write_cast(const Address &p_target, const Address &p_source, const GDScriptDataType &p_type) {
	inner->write_cast(p_target, p_source, p_type);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["source"] = serialize_address(p_source);
	d["type"] = serialize_type(p_type);
	_push_op("cast", d);
}

void GDScriptIRRecorder::write_call(const Address &p_target, const Address &p_base, const StringName &p_function_name, const Vector<Address> &p_arguments) {
	inner->write_call(p_target, p_base, p_function_name, p_arguments);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["base"] = serialize_address(p_base);
	d["name"] = String(p_function_name);
	d["args"] = serialize_addresses(p_arguments);
	_push_op("call", d);
}

void GDScriptIRRecorder::write_super_call(const Address &p_target, const StringName &p_function_name, const Vector<Address> &p_arguments) {
	inner->write_super_call(p_target, p_function_name, p_arguments);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["name"] = String(p_function_name);
	d["args"] = serialize_addresses(p_arguments);
	_push_op("super_call", d);
}

void GDScriptIRRecorder::write_call_async(const Address &p_target, const Address &p_base, const StringName &p_function_name, const Vector<Address> &p_arguments) {
	inner->write_call_async(p_target, p_base, p_function_name, p_arguments);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["base"] = serialize_address(p_base);
	d["name"] = String(p_function_name);
	d["args"] = serialize_addresses(p_arguments);
	_push_op("call_async", d);
}

void GDScriptIRRecorder::write_call_utility(const Address &p_target, const StringName &p_function, const Vector<Address> &p_arguments) {
	inner->write_call_utility(p_target, p_function, p_arguments);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["name"] = String(p_function);
	d["args"] = serialize_addresses(p_arguments);
	_push_op("call_utility", d);
}

void GDScriptIRRecorder::write_call_gdscript_utility(const Address &p_target, const StringName &p_function, const Vector<Address> &p_arguments) {
	inner->write_call_gdscript_utility(p_target, p_function, p_arguments);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["name"] = String(p_function);
	d["args"] = serialize_addresses(p_arguments);
	_push_op("call_gdscript_utility", d);
}

void GDScriptIRRecorder::write_call_builtin_type(const Address &p_target, const Address &p_base, Variant::Type p_type, const StringName &p_method, const Vector<Address> &p_arguments) {
	inner->write_call_builtin_type(p_target, p_base, p_type, p_method, p_arguments);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["base"] = serialize_address(p_base);
	d["builtin"] = Variant::get_type_name(p_type);
	d["name"] = String(p_method);
	d["args"] = serialize_addresses(p_arguments);
	_push_op("call_builtin", d);
}

void GDScriptIRRecorder::write_call_builtin_type_static(const Address &p_target, Variant::Type p_type, const StringName &p_method, const Vector<Address> &p_arguments) {
	inner->write_call_builtin_type_static(p_target, p_type, p_method, p_arguments);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["builtin"] = Variant::get_type_name(p_type);
	d["name"] = String(p_method);
	d["args"] = serialize_addresses(p_arguments);
	_push_op("call_builtin_static", d);
}

void GDScriptIRRecorder::write_call_native_static(const Address &p_target, const StringName &p_class, const StringName &p_method, const Vector<Address> &p_arguments) {
	inner->write_call_native_static(p_target, p_class, p_method, p_arguments);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["class"] = String(p_class);
	d["name"] = String(p_method);
	d["args"] = serialize_addresses(p_arguments);
	_push_op("call_native_static", d);
}

void GDScriptIRRecorder::write_call_native_static_validated(const Address &p_target, const MethodBind *p_method, const Vector<Address> &p_arguments) {
	inner->write_call_native_static_validated(p_target, p_method, p_arguments);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["class"] = p_method ? String(p_method->get_instance_class()) : "";
	d["name"] = p_method ? String(p_method->get_name()) : "";
	d["has_return"] = p_method ? p_method->has_return() : false;
	d["args"] = serialize_addresses(p_arguments);
	_push_op("call_native_static_validated", d);
}

void GDScriptIRRecorder::write_call_method_bind(const Address &p_target, const Address &p_base, const MethodBind *p_method, const Vector<Address> &p_arguments) {
	inner->write_call_method_bind(p_target, p_base, p_method, p_arguments);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["base"] = serialize_address(p_base);
	d["class"] = p_method ? String(p_method->get_instance_class()) : "";
	d["name"] = p_method ? String(p_method->get_name()) : "";
	d["has_return"] = p_method ? p_method->has_return() : false;
	d["args"] = serialize_addresses(p_arguments);
	_push_op("call_method_bind", d);
}

void GDScriptIRRecorder::write_call_method_bind_validated(const Address &p_target, const Address &p_base, const MethodBind *p_method, const Vector<Address> &p_arguments) {
	inner->write_call_method_bind_validated(p_target, p_base, p_method, p_arguments);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["base"] = serialize_address(p_base);
	d["class"] = p_method ? String(p_method->get_instance_class()) : "";
	d["name"] = p_method ? String(p_method->get_name()) : "";
	d["has_return"] = p_method ? p_method->has_return() : false;
	d["args"] = serialize_addresses(p_arguments);
	_push_op("call_method_bind_validated", d);
}

void GDScriptIRRecorder::write_call_self(const Address &p_target, const StringName &p_function_name, const Vector<Address> &p_arguments) {
	inner->write_call_self(p_target, p_function_name, p_arguments);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["name"] = String(p_function_name);
	d["args"] = serialize_addresses(p_arguments);
	_push_op("call_self", d);
}

void GDScriptIRRecorder::write_call_self_async(const Address &p_target, const StringName &p_function_name, const Vector<Address> &p_arguments) {
	inner->write_call_self_async(p_target, p_function_name, p_arguments);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["name"] = String(p_function_name);
	d["args"] = serialize_addresses(p_arguments);
	_push_op("call_self_async", d);
}

void GDScriptIRRecorder::write_lambda(const Address &p_target, GDScriptFunction *p_function, const Vector<Address> &p_captures, bool p_use_self) {
	inner->write_lambda(p_target, p_function, p_captures, p_use_self);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["lambda_id"] = g_ir_session.lambda_ids.has(p_function) ? g_ir_session.lambda_ids[p_function] : 0;
	d["captures"] = serialize_addresses(p_captures);
	d["use_self"] = p_use_self;
	_push_op("lambda", d);
}

void GDScriptIRRecorder::write_construct(const Address &p_target, Variant::Type p_type, const Vector<Address> &p_arguments) {
	inner->write_construct(p_target, p_type, p_arguments);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["builtin"] = Variant::get_type_name(p_type);
	d["args"] = serialize_addresses(p_arguments);
	_push_op("construct", d);
}

void GDScriptIRRecorder::write_construct_array(const Address &p_target, const Vector<Address> &p_arguments) {
	inner->write_construct_array(p_target, p_arguments);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["args"] = serialize_addresses(p_arguments);
	_push_op("construct_array", d);
}

void GDScriptIRRecorder::write_construct_typed_array(const Address &p_target, const GDScriptDataType &p_element_type, const Vector<Address> &p_arguments) {
	inner->write_construct_typed_array(p_target, p_element_type, p_arguments);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["element_type"] = serialize_type(p_element_type);
	d["args"] = serialize_addresses(p_arguments);
	_push_op("construct_typed_array", d);
}

void GDScriptIRRecorder::write_construct_dictionary(const Address &p_target, const Vector<Address> &p_arguments) {
	inner->write_construct_dictionary(p_target, p_arguments);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["args"] = serialize_addresses(p_arguments);
	_push_op("construct_dict", d);
}

void GDScriptIRRecorder::write_construct_typed_dictionary(const Address &p_target, const GDScriptDataType &p_key_type, const GDScriptDataType &p_value_type, const Vector<Address> &p_arguments) {
	inner->write_construct_typed_dictionary(p_target, p_key_type, p_value_type, p_arguments);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["key_type"] = serialize_type(p_key_type);
	d["value_type"] = serialize_type(p_value_type);
	d["args"] = serialize_addresses(p_arguments);
	_push_op("construct_typed_dict", d);
}

void GDScriptIRRecorder::write_await(const Address &p_target, const Address &p_operand) {
	inner->write_await(p_target, p_operand);
	Dictionary d;
	d["target"] = serialize_address(p_target);
	d["operand"] = serialize_address(p_operand);
	_push_op("await", d);
}

void GDScriptIRRecorder::write_if(const Address &p_condition) {
	inner->write_if(p_condition);
	Dictionary d;
	d["condition"] = serialize_address(p_condition);
	_push_op("if", d);
}

void GDScriptIRRecorder::write_else() {
	inner->write_else();
	_push_op("else");
}

void GDScriptIRRecorder::write_endif() {
	inner->write_endif();
	_push_op("endif");
}

void GDScriptIRRecorder::write_jump_if_shared(const Address &p_value) {
	inner->write_jump_if_shared(p_value);
	Dictionary d;
	d["value"] = serialize_address(p_value);
	_push_op("jump_if_shared", d);
}

void GDScriptIRRecorder::write_end_jump_if_shared() {
	inner->write_end_jump_if_shared();
	_push_op("end_jump_if_shared");
}

void GDScriptIRRecorder::start_for(const GDScriptDataType &p_iterator_type, const GDScriptDataType &p_list_type, bool p_is_range) {
	inner->start_for(p_iterator_type, p_list_type, p_is_range);
	Dictionary d;
	d["iterator_type"] = serialize_type(p_iterator_type);
	d["list_type"] = serialize_type(p_list_type);
	d["is_range"] = p_is_range;
	_push_op("start_for", d);
}

void GDScriptIRRecorder::write_for_list_assignment(const Address &p_list) {
	inner->write_for_list_assignment(p_list);
	Dictionary d;
	d["list"] = serialize_address(p_list);
	_push_op("for_list", d);
}

void GDScriptIRRecorder::write_for_range_assignment(const Address &p_from, const Address &p_to, const Address &p_step) {
	inner->write_for_range_assignment(p_from, p_to, p_step);
	Dictionary d;
	d["from"] = serialize_address(p_from);
	d["to"] = serialize_address(p_to);
	d["step"] = serialize_address(p_step);
	_push_op("for_range", d);
}

void GDScriptIRRecorder::write_for(const Address &p_variable, bool p_use_conversion, bool p_is_range) {
	inner->write_for(p_variable, p_use_conversion, p_is_range);
	Dictionary d;
	d["variable"] = serialize_address(p_variable);
	d["convert"] = p_use_conversion;
	d["is_range"] = p_is_range;
	_push_op("for", d);
}

void GDScriptIRRecorder::write_endfor(bool p_is_range) {
	inner->write_endfor(p_is_range);
	Dictionary d;
	d["is_range"] = p_is_range;
	_push_op("endfor", d);
}

void GDScriptIRRecorder::start_while_condition() {
	inner->start_while_condition();
	_push_op("start_while");
}

void GDScriptIRRecorder::write_while(const Address &p_condition) {
	inner->write_while(p_condition);
	Dictionary d;
	d["condition"] = serialize_address(p_condition);
	_push_op("while", d);
}

void GDScriptIRRecorder::write_endwhile() {
	inner->write_endwhile();
	_push_op("endwhile");
}

void GDScriptIRRecorder::write_break() {
	inner->write_break();
	_push_op("break");
}

void GDScriptIRRecorder::write_continue() {
	inner->write_continue();
	_push_op("continue");
}

void GDScriptIRRecorder::write_breakpoint() {
	inner->write_breakpoint();
	_push_op("breakpoint");
}

void GDScriptIRRecorder::write_newline(int p_line) {
	inner->write_newline(p_line);
	Dictionary d;
	d["line"] = p_line;
	_push_op("line", d);
}

void GDScriptIRRecorder::write_return(const Address &p_return_value, bool p_use_conversion) {
	inner->write_return(p_return_value, p_use_conversion);
	Dictionary d;
	d["value"] = serialize_address(p_return_value);
	d["convert"] = p_use_conversion;
	_push_op("return", d);
}

void GDScriptIRRecorder::write_assert(const Address &p_test, const Address &p_message) {
	inner->write_assert(p_test, p_message);
	Dictionary d;
	d["test"] = serialize_address(p_test);
	d["message"] = serialize_address(p_message);
	_push_op("assert", d);
}

void GDScriptIRRecorder::record_class_metadata(GDScript *p_script, const GDScriptParser::ClassNode *p_class, const GDScriptParser *p_parser) {
	if (!g_ir_session.active || !p_script) {
		return;
	}

	String key = script_key_for(p_script);
	if (key.is_empty()) {
		return;
	}

	Dictionary cls;
	cls["key"] = key;
	cls["path"] = p_script->get_path();
	cls["global_name"] = String(p_script->global_name);
	cls["local_name"] = String(p_script->local_name);
	cls["owner_key"] = p_script->_owner ? script_key_for(p_script->_owner) : "";
#ifdef DEBUG_ENABLED
	if (!p_script->_owner) {
		Array warnings;
		for (const GDScriptWarning &warning : p_parser->get_warnings()) {
			warnings.push_back(vformat("~~ WARNING at line %d: (%s) %s", warning.start_line, warning.get_name(), warning.get_message()));
		}
		cls["warnings"] = warnings;
	}
#endif
	cls["is_tool"] = p_script->tool;
	cls["is_abstract"] = p_script->_is_abstract;
	cls["native_base"] = p_script->native.is_valid() ? String(p_script->native->get_name()) : String(p_script->get_instance_base_type());
	const ClassDB::APIType api = ClassDB::get_api_type(p_script->get_instance_base_type());
	cls["extension_base"] = api == ClassDB::API_EXTENSION || api == ClassDB::API_EDITOR_EXTENSION;
	cls["base_script_key"] = p_script->base.is_valid() ? script_key_for(p_script->base.ptr()) : "";
	cls["base_script_path"] = p_script->base.is_valid() ? p_script->base->get_path() : "";

	Array members_arr;
	for (const KeyValue<StringName, GDScript::MemberInfo> &E : p_script->member_indices) {
		if (!p_script->members.has(E.key)) {
			continue;
		}
		String mname = String(E.key);
		if (mname.begins_with("@group_")) {
			continue;
		}
		Dictionary m;
		m["name"] = mname;
		m["index"] = E.value.index;
		m["type"] = serialize_type(E.value.data_type);
		m["getter"] = String(E.value.getter);
		m["setter"] = String(E.value.setter);
		m["usage"] = (int64_t)E.value.property_info.usage;
		m["hint"] = (int64_t)E.value.property_info.hint;
		m["hint_string"] = E.value.property_info.hint_string;
		m["exported"] = (E.value.property_info.usage & PROPERTY_USAGE_EDITOR) != 0;
		Variant def_val;
		if (p_script->get_property_default_value(E.key, def_val)) {
			m["default"] = serialize_variant(def_val);
		}
		members_arr.push_back(m);
	}
	cls["members"] = members_arr;

	// Also record full member index table (including inherited) so Address::MEMBER slots resolve unambiguously.
	Array all_members_arr;
	for (const KeyValue<StringName, GDScript::MemberInfo> &E : p_script->member_indices) {
		Dictionary m;
		m["name"] = String(E.key);
		m["index"] = E.value.index;
		m["type"] = serialize_type(E.value.data_type);
		all_members_arr.push_back(m);
	}
	cls["member_slots"] = all_members_arr;

	Array statics_arr;
	for (const KeyValue<StringName, GDScript::MemberInfo> &E : p_script->static_variables_indices) {
		Dictionary s;
		s["name"] = String(E.key);
		s["index"] = E.value.index;
		s["type"] = serialize_type(E.value.data_type);
		statics_arr.push_back(s);
	}
	cls["static_vars"] = statics_arr;

	Array consts_arr;
	for (const KeyValue<StringName, Variant> &E : p_script->constants) {
		Dictionary c;
		c["name"] = String(E.key);
		c["value"] = serialize_variant(E.value);
		consts_arr.push_back(c);
	}
	cls["constants"] = consts_arr;

	Array signals_arr;
	for (const KeyValue<StringName, MethodInfo> &E : p_script->_signals) {
		Dictionary sig;
		sig["name"] = String(E.key);
		Array sargs;
		for (const PropertyInfo &pi : E.value.arguments) {
			Dictionary sa;
			sa["name"] = pi.name;
			sa["type"] = Variant::get_type_name(pi.type);
			sa["class_name"] = String(pi.class_name);
			sargs.push_back(sa);
		}
		sig["args"] = sargs;
		signals_arr.push_back(sig);
	}
	cls["signals"] = signals_arr;

	Array subclasses_arr;
	for (const KeyValue<StringName, Ref<GDScript>> &E : p_script->subclasses) {
		Dictionary sub;
		sub["name"] = String(E.key);
		sub["key"] = script_key_for(E.value.ptr());
		subclasses_arr.push_back(sub);
	}
	cls["subclasses"] = subclasses_arr;

	if (p_class) {
		Array onready_arr;
		for (const GDScriptParser::ClassNode::Member &mem : p_class->members) {
			if (mem.type == GDScriptParser::ClassNode::Member::VARIABLE && mem.variable && mem.variable->onready) {
				onready_arr.push_back(String(mem.variable->identifier->name));
			}
		}
		cls["onready_members"] = onready_arr;
	}

	if (g_ir_session.script_functions.has(key)) {
		cls["functions"] = g_ir_session.script_functions[key];
	} else {
		cls["functions"] = Array();
	}

	if (!g_ir_session.scripts.has(key)) {
		g_ir_session.script_order.push_back(key);
	}
	g_ir_session.scripts[key] = cls;
}

Error GDScriptIRRecorder::extract_project_to_file(const String &p_output_path) {
	g_ir_session.reset();
	g_ir_session.active = true;

	Vector<String> gd_files;
	collect_gd_files("res://", gd_files);
	gd_files.sort();

	Array errors;
	for (int i = 0; i < gd_files.size(); i++) {
		Error load_err = OK;
		Ref<Resource> res = ResourceLoader::load(gd_files[i], "GDScript", ResourceFormatLoader::CACHE_MODE_IGNORE, &load_err);
		Ref<GDScript> script = res;
		if (load_err != OK || script.is_null() || !script->is_script_valid()) {
			Dictionary e;
			e["path"] = gd_files[i];
			e["error"] = (int)(load_err == OK ? ERR_COMPILATION_FAILED : load_err);
			errors.push_back(e);
		}
	}

	g_ir_session.active = false;

	Dictionary root;
	root["format"] = "2dog.gdir.v1";
	root["godot_version"] = VERSION_FULL_CONFIG;

	Array scripts_arr;
	for (int i = 0; i < g_ir_session.script_order.size(); i++) {
		const String &k = g_ir_session.script_order[i];
		Dictionary cls = g_ir_session.scripts[k];
		if (g_ir_session.script_functions.has(k)) {
			cls["functions"] = g_ir_session.script_functions[k];
		}
		scripts_arr.push_back(cls);
	}
	root["scripts"] = scripts_arr;
	root["errors"] = errors;

	String json = JSON::stringify(root, "  ", false, true);
	Ref<FileAccess> out = FileAccess::open(p_output_path, FileAccess::WRITE);
	if (out.is_null()) {
		ERR_PRINT(vformat("GDScriptIRRecorder: failed to write '%s'.", p_output_path));
		g_ir_session.reset();
		return ERR_CANT_CREATE;
	}
	out->store_string(json);
	out->flush();
	g_ir_session.reset();
	return OK;
}

#endif // TOOLS_ENABLED
