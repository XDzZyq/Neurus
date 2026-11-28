#pragma once

#include "editor/events/ShaderEvents.hpp"
#include "core/Log.hpp"
#include <algorithm>

namespace neurus::shader_edit {

template<class Fn>
bool VisitElement(neurus::ShaderStruct& parsed, neurus::ShaderSection section,
                  int fieldIndex, Fn&& fn)
{
	auto visit = [&](auto& list) -> bool {
		if (fieldIndex < 0 || fieldIndex >= static_cast<int>(list.size())) return false;
		fn(list[fieldIndex]);
		return true;
	};

	switch (section)
	{
	case neurus::ShaderSection::Attributes:    return visit(parsed.AB_list);
	case neurus::ShaderSection::PassOutputs:   return visit(parsed.pass_list);
	case neurus::ShaderSection::Inputs:        return visit(parsed.input_list);
	case neurus::ShaderSection::Outputs:       return visit(parsed.output_list);
	case neurus::ShaderSection::Uniforms:      return visit(parsed.uniform_list);
	case neurus::ShaderSection::Functions:     return visit(parsed.func_list);
	case neurus::ShaderSection::PushConstants: return visit(parsed.push_constants);
	case neurus::ShaderSection::StructDefs:    return visit(parsed.struct_def_list);
	}
	return false;
}

// ---------------------------------------------------------------------------
// ApplyFieldEdit: write the UI's single {field, value} onto a live element.
//
// One small overload per element type translates a property name + string value
// onto its members. Unknown field names are ignored (the caller's before==after
// diff then skips the edit); type fields update the paired ParaType enum too.
// ---------------------------------------------------------------------------

/** @brief Edits an S_IO element (attribute / pass output / struct member). */
inline void ApplyFieldEdit(neurus::S_IO& io, int /*subFieldIndex*/,
                    const std::string& field, const std::string& value)
{
	if (field == "type")
	{
		io.type = neurus::ShaderStruct::ParseType(value);
		io.typeName = value;
	}
	else if (field == "name")
	{
		io.name = value;
	}
}

/** @brief Edits an S_Uniform element (uniform / input / output variable). */
inline void ApplyFieldEdit(neurus::S_Uniform& u, int /*subFieldIndex*/,
                    const std::string& field, const std::string& value)
{
	if (field == "type")
	{
		u.type = neurus::ShaderStruct::ParseType(value);
		u.actualType = value;
	}
	else if (field == "name")
	{
		u.name = value;
	}
}

/** @brief Edits an S_Func element (function / const definition). */
inline void ApplyFieldEdit(neurus::S_Func& f, int /*subFieldIndex*/,
                    const std::string& field, const std::string& value)
{
	if (field == "name") f.name = value;
	else if (field == "type") f.returnType = neurus::ShaderStruct::ParseType(value);
}

/** @brief Edits an S_PushConstant element (push-constant block member). */
inline void ApplyFieldEdit(neurus::S_PushConstant& pc, int /*subFieldIndex*/,
                    const std::string& field, const std::string& value)
{
	if (field == "name") pc.name = value;
	else if (field == "type") pc.typeName = value;
}

/**
 * @brief Edits an S_StructDef element (struct definition or one of its members).
 *
 * subFieldIndex < 0 edits the struct definition itself (name / varName);
 * subFieldIndex >= 0 edits member field [subFieldIndex].
 */
inline void ApplyFieldEdit(neurus::S_StructDef& sd, int subFieldIndex,
                    const std::string& field, const std::string& value)
{
	if (subFieldIndex < 0)
	{
		if (field == "name") sd.name = value;
		else if (field == "type") sd.varName = value;
	}
	else if (subFieldIndex < static_cast<int>(sd.fields.size()))
	{
		ApplyFieldEdit(sd.fields[subFieldIndex], -1, field, value);
	}
}


inline std::string UniqueName(const std::string& base, const std::vector<std::string>& existing)
{
	auto exists = [&](const std::string& n) {
		return std::find(existing.begin(), existing.end(), n) != existing.end();
	};
	if (!exists(base)) return base;
	for (int i = 2; ; ++i)
	{
		std::string candidate = base + "_" + std::to_string(i);
		if (!exists(candidate)) return candidate;
	}
}

/**
 * @brief Appends a new default entry to a ShaderStruct container.
 *
 * Dispatches on ShaderSection to append a default-constructed entry to the
 * correct vector; StructDefs with subFieldIndex >= 0 appends a member field.
 * Generated GLSL is refreshed only on the next compile.
 *
 * @return true if an entry was actually appended, false otherwise.
 */
inline bool AppendDefault(neurus::ShaderStruct& parsed, neurus::ShaderSection section, int subFieldIndex)
{
	bool changed = false;

	switch (section)
	{
	case neurus::ShaderSection::Attributes:
	{
		std::vector<std::string> names;
		for (const auto& io : parsed.AB_list) names.push_back(io.name);
		parsed.AB_list.push_back({static_cast<int>(parsed.AB_list.size()),
		                          UniqueName("new_attr", names), neurus::ParaType::FLOAT, "", neurus::Interp::Smooth});
		changed = true;
		break;
	}
	case neurus::ShaderSection::PassOutputs:
	{
		std::vector<std::string> names;
		for (const auto& io : parsed.pass_list) names.push_back(io.name);
		parsed.pass_list.push_back({static_cast<int>(parsed.pass_list.size()),
		                            UniqueName("new_output", names), neurus::ParaType::FLOAT, "", neurus::Interp::Smooth});
		changed = true;
		break;
	}
	case neurus::ShaderSection::Inputs:
	{
		std::vector<std::string> names;
		for (const auto& u : parsed.input_list) names.push_back(u.name);
		parsed.input_list.push_back({UniqueName("new_input", names), neurus::ParaType::FLOAT, 1, -1, "", ""});
		changed = true;
		break;
	}
	case neurus::ShaderSection::Outputs:
	{
		std::vector<std::string> names;
		for (const auto& u : parsed.output_list) names.push_back(u.name);
		parsed.output_list.push_back({UniqueName("new_output", names), neurus::ParaType::FLOAT, 1, -1, "", ""});
		changed = true;
		break;
	}
	case neurus::ShaderSection::Uniforms:
	{
		std::vector<std::string> names;
		for (const auto& u : parsed.uniform_list) names.push_back(u.name);
		parsed.uniform_list.push_back({UniqueName("new_uniform", names), neurus::ParaType::FLOAT, 1, -1, "", ""});
		changed = true;
		break;
	}
	case neurus::ShaderSection::Functions:
	{
		std::vector<std::string> names;
		for (const auto& f : parsed.func_list) names.push_back(f.name);
		parsed.func_list.push_back({neurus::ParaType::FLOAT, UniqueName("new_func", names), "", {}});
		changed = true;
		break;
	}
	case neurus::ShaderSection::PushConstants:
	{
		std::vector<std::string> names;
		for (const auto& pc : parsed.push_constants) names.push_back(pc.name);
		parsed.push_constants.push_back({UniqueName("new_pc", names), 0, 0, "float"});
		changed = true;
		break;
	}
	case neurus::ShaderSection::StructDefs:
		if (subFieldIndex < 0)
		{
			// Add a new struct definition
			std::vector<std::string> names;
			for (const auto& sd : parsed.struct_def_list) names.push_back(sd.name);
			parsed.struct_def_list.push_back({0, UniqueName("NewStruct", names), {}, ""});
			changed = true;
		}
		else if (subFieldIndex < static_cast<int>(parsed.struct_def_list.size()))
		{
			// Add a member field to the specified struct definition
			auto& fields = parsed.struct_def_list[subFieldIndex].fields;
			std::vector<std::string> names;
			for (const auto& mf : fields) names.push_back(mf.name);
			fields.push_back({0, UniqueName("new_field", names), neurus::ParaType::FLOAT, "", neurus::Interp::Smooth});
			changed = true;
		}
		break;
	}

	if (changed)
	{
		NEURUS_LOG("[ShaderController] Field added: section=" << static_cast<int>(section)
		           << " subIdx=" << subFieldIndex);
	}

	return changed;
}

} // namespace neurus::shader_edit
