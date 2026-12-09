#include "models/ShaderStructModel.hpp"

#include "ui/utils/I18n.hpp"
#include "asset/data/shader/ShaderGraphData.hpp"

#include <QFont>

namespace neurus
{

ShaderStructModel::ShaderStructModel(QObject* parent)
	: QAbstractItemModel(parent)
{
}

QModelIndex ShaderStructModel::index(int row, int column, const QModelIndex& parent) const
{
	if (!m_root)
		return QModelIndex();
	if (row < 0 || column < 0 || column >= 4)
		return QModelIndex();

	Node* parentNode = parent.isValid() ? static_cast<Node*>(parent.internalPointer()) : m_root.get();
	if (row < 0 || row >= static_cast<int>(parentNode->children.size()))
		return QModelIndex();

	return createIndex(row, column, parentNode->children[row].get());
}

QModelIndex ShaderStructModel::parent(const QModelIndex& child) const
{
	if (!child.isValid())
		return QModelIndex();

	Node* childNode = static_cast<Node*>(child.internalPointer());
	Node* parentNode = childNode->parent;
	if (!parentNode || parentNode == m_root.get())
		return QModelIndex();

	Node* grandParent = parentNode->parent;
	if (!grandParent)
		return QModelIndex();

	for (int i = 0; i < static_cast<int>(grandParent->children.size()); ++i)
	{
		if (grandParent->children[i].get() == parentNode)
			return createIndex(i, 0, parentNode);
	}
	return QModelIndex();
}

int ShaderStructModel::rowCount(const QModelIndex& parent) const
{
	if (!m_root)
		return 0;

	Node* parentNode = parent.isValid() ? static_cast<Node*>(parent.internalPointer()) : m_root.get();
	return static_cast<int>(parentNode->children.size());
}

int ShaderStructModel::columnCount(const QModelIndex& /*parent*/) const
{
	return 4;
}

QVariant ShaderStructModel::data(const QModelIndex& index, int role) const
{
	if (!index.isValid() || !m_struct)
		return QVariant();

	Node* node = static_cast<Node*>(index.internalPointer());

	if (role == Qt::DisplayRole || role == Qt::EditRole)
		return index.column() >= 2 ? detailString(node, index.column()) : nodeString(node, index.column());

	if (role == Qt::FontRole && node->type == NodeSection)
	{
		QFont font;
		font.setBold(true);
		return font;
	}

	if (role == RoleNodeType)
		return static_cast<int>(node->type);
	if (role == RoleSection)
		return node->sectionIndex;
	if (role == RoleFieldIndex)
		return node->fieldIndex;
	if (role == RoleSubFieldIndex)
		return node->memberIndex;
	if (role == RoleFunctionIdentity && node->type == NodeField
		&& node->sectionIndex == static_cast<int>(ShaderSection::Functions))
	{
		const auto& function = m_struct->func_list[node->fieldIndex];
		std::string identity = function.name + "(";
		for (const auto& [type, name, spelling] : function.args)
			identity += (spelling.empty() ? ShaderStruct::ParseType(type) : spelling) + ",";
		return QString::fromStdString(identity + ")");
	}
	if (role == RoleDeclarationIdentity && node->type != NodeSection)
	{
		const auto section = static_cast<ShaderSection>(node->sectionIndex);
		if (section == ShaderSection::UniformBuffers || section == ShaderSection::StorageBuffers)
		{
			const auto& block = getStruct(node->sectionIndex, node->fieldIndex);
			std::string identity = block.varName;
			if (node->type == NodeStructMember) identity += "." + block.fields[node->memberIndex].name;
			return QString::fromStdString(identity);
		}
		if (section == ShaderSection::PushConstants)
			return QString::fromStdString(m_struct->push_constants_var + "." + m_struct->push_constants[node->fieldIndex].name);
		if (section == ShaderSection::Attributes || section == ShaderSection::PassOutputs
			|| section == ShaderSection::Inputs || section == ShaderSection::Outputs || section == ShaderSection::Uniforms)
			return nodeString(node, 1);
	}

	return QVariant();
}

bool ShaderStructModel::setData(const QModelIndex& index, const QVariant& value, int role)
{
	if (role != Qt::EditRole || !index.isValid() || !m_struct)
		return false;

	Node* node = static_cast<Node*>(index.internalPointer());
	if (node->type == NodeSection)
		return false;

	const QString field = editField(node, index.column());
	if (field.isEmpty()) return false;
	int subFieldIndex = (node->type == NodeStructMember) ? node->memberIndex : -1;

	emit fieldEdited(static_cast<ShaderSection>(node->sectionIndex), node->fieldIndex,
	                 subFieldIndex, field, value.toString());
	return true;
}

Qt::ItemFlags ShaderStructModel::flags(const QModelIndex& index) const
{
	if (!index.isValid())
		return Qt::NoItemFlags;

	Node* node = static_cast<Node*>(index.internalPointer());
	if (node->type == NodeSection)
		return Qt::ItemIsEnabled;

	return Qt::ItemIsEnabled | Qt::ItemIsSelectable
		| (editField(node, index.column()).isEmpty() ? Qt::NoItemFlags : Qt::ItemIsEditable);
}

QVariant ShaderStructModel::headerData(int section, Qt::Orientation orientation, int role) const
{
	if (orientation == Qt::Horizontal && role == Qt::DisplayRole)
	{
		auto& i18n = I18n::instance();
		if (section == 0) return i18n.translate("Type");
		if (section == 1) return i18n.translate("Name");
		if (section == 2) return i18n.translate("Layout / Value");
		if (section == 3) return i18n.translate("Details");
	}
	return QVariant();
}

void ShaderStructModel::Retranslate()
{
	emit headerDataChanged(Qt::Horizontal, 0, 3);
	if (!m_root || m_root->children.empty())
		return;

	// Only the section rows carry translated text, and they are exactly the
	// top-level rows; their children are shader identifiers, which are code,
	// not UI text.
	const int last = static_cast<int>(m_root->children.size()) - 1;
	emit dataChanged(index(0, 0), index(last, 0), { Qt::DisplayRole });
}

void ShaderStructModel::setShaderStruct(const ShaderStruct* shaderStruct, const ShaderGraphData* graph)
{
	beginResetModel();
	m_struct = shaderStruct;
	m_graph = graph;
	buildTree();
	endResetModel();
}

void ShaderStructModel::buildTree()
{
	m_root = std::make_unique<Node>();
	m_root->type = NodeSection;
	m_root->sectionIndex = -1;

	if (!m_struct)
		return;

	addSection(ShaderSection::Attributes, static_cast<int>(m_struct->AB_list.size()));
	addSection(ShaderSection::PassOutputs, static_cast<int>(m_struct->pass_list.size()));
	addSection(ShaderSection::Inputs, static_cast<int>(m_struct->input_list.size()));
	addSection(ShaderSection::Outputs, static_cast<int>(m_struct->output_list.size()));
	addSection(ShaderSection::Uniforms, static_cast<int>(m_struct->uniform_list.size()));
	addSection(ShaderSection::StructDefs, static_cast<int>(m_struct->struct_def_list.size()));
	addSection(ShaderSection::Functions, static_cast<int>(m_struct->func_list.size()));
	addSection(ShaderSection::PushConstants, static_cast<int>(m_struct->push_constants.size()));
	addSection(ShaderSection::UniformBuffers, static_cast<int>(m_struct->ubuffer_list.size()));
	addSection(ShaderSection::StorageBuffers, static_cast<int>(m_struct->SB_list.size()));
	addSection(ShaderSection::SpecializationConstants, static_cast<int>(m_struct->spec_constants.size()));
	addSection(ShaderSection::StageSettings, 4);
}

void ShaderStructModel::addSection(ShaderSection section, int count)
{
	auto sectionNode = std::make_unique<Node>();
	sectionNode->type = NodeSection;
	sectionNode->sectionIndex = static_cast<int>(section);
	sectionNode->parent = m_root.get();
	Node* sectionPtr = sectionNode.get();
	m_root->children.push_back(std::move(sectionNode));

	if (section == ShaderSection::StructDefs || section == ShaderSection::UniformBuffers
		|| section == ShaderSection::StorageBuffers)
	{
		for (int i = 0; i < count; ++i)
		{
			auto structNode = std::make_unique<Node>();
			structNode->type = NodeStructDef;
			structNode->sectionIndex = static_cast<int>(section);
			structNode->fieldIndex = i;
			structNode->parent = sectionPtr;
			Node* structPtr = structNode.get();
			sectionPtr->children.push_back(std::move(structNode));

			const auto& fields = getStruct(static_cast<int>(section), i).fields;
			for (int j = 0; j < static_cast<int>(fields.size()); ++j)
			{
				auto memberNode = std::make_unique<Node>();
				memberNode->type = NodeStructMember;
				memberNode->sectionIndex = static_cast<int>(section);
				memberNode->fieldIndex = i;
				memberNode->memberIndex = j;
				memberNode->parent = structPtr;
				structPtr->children.push_back(std::move(memberNode));
			}
		}
	}
	else
	{
		for (int i = 0; i < count; ++i)
		{
			auto fieldNode = std::make_unique<Node>();
			fieldNode->type = NodeField;
			fieldNode->sectionIndex = static_cast<int>(section);
			fieldNode->fieldIndex = i;
			fieldNode->parent = sectionPtr;
			sectionPtr->children.push_back(std::move(fieldNode));
		}
	}
}

QString ShaderStructModel::nodeString(const Node* node, int column) const
{
	if (!m_struct)
		return "";

	switch (node->type)
	{
		case NodeSection:
			return column == 0 ? sectionTitle(node->sectionIndex) : "";

		case NodeField:
		{
			switch (static_cast<ShaderSection>(node->sectionIndex))
			{
				case ShaderSection::Attributes:
				{
					const S_IO& io = m_struct->AB_list[node->fieldIndex];
					return column == 0
						? QString::fromStdString(io.typeName.empty() ? ShaderStruct::ParseType(io.type) : io.typeName)
						: QString::fromStdString(io.name);
				}
				case ShaderSection::PassOutputs:
				{
					const S_IO& io = m_struct->pass_list[node->fieldIndex];
					return column == 0
						? QString::fromStdString(io.typeName.empty() ? ShaderStruct::ParseType(io.type) : io.typeName)
						: QString::fromStdString(io.name);
				}
				case ShaderSection::Inputs:
				case ShaderSection::Outputs:
				case ShaderSection::Uniforms:
				{
					const S_Uniform& u = getUniform(node->sectionIndex, node->fieldIndex);
					return column == 0
						? QString::fromStdString(u.actualType.empty() ? ShaderStruct::ParseType(u.type) : u.actualType)
						: QString::fromStdString(u.name);
				}
				case ShaderSection::Functions:
				{
					const S_Func& f = m_struct->func_list[node->fieldIndex];
					return column == 0
						? QString::fromStdString(f.returnTypeName.empty() ? ShaderStruct::ParseType(f.returnType) : f.returnTypeName)
						: QString::fromStdString(f.name);
				}
				case ShaderSection::PushConstants:
				{
					const S_PushConstant& pc = m_struct->push_constants[node->fieldIndex];
					return column == 0
						? QString::fromStdString(pc.typeName)
						: QString::fromStdString(pc.name);
				}
				case ShaderSection::SpecializationConstants:
				{
					const auto& value = m_struct->spec_constants[node->fieldIndex];
					return QString::fromStdString(column == 0 ? ShaderStruct::ParseType(value.type) : value.name);
				}
				case ShaderSection::StageSettings:
				{
					if (column == 0) return {};
					static const char* names[] = {"version", "local_size_x", "local_size_y", "local_size_z"};
					return QString::fromLatin1(names[node->fieldIndex]);
				}
				default:
					return "";
			}
		}

case NodeStructDef:
	{
		const auto& sd = getStruct(node->sectionIndex, node->fieldIndex);
		return QString::fromStdString(column == 0 ? sd.name : sd.varName);
	}

		case NodeStructMember:
		{
			const auto& member = getStruct(node->sectionIndex, node->fieldIndex).fields[node->memberIndex];
			return column == 0
				? QString::fromStdString(member.typeName.empty() ? ShaderStruct::ParseType(member.type) : member.typeName)
				: QString::fromStdString(member.name);
		}
	}
	return "";
}

const S_StructDef& ShaderStructModel::getStruct(int sectionIndex, int fieldIndex) const
{
	const auto section = static_cast<ShaderSection>(sectionIndex);
	if (section == ShaderSection::UniformBuffers) return m_struct->ubuffer_list.at(fieldIndex);
	if (section == ShaderSection::StorageBuffers) return m_struct->SB_list.at(fieldIndex);
	return m_struct->struct_def_list.at(fieldIndex);
}

QString ShaderStructModel::editField(const Node* node, int column) const
{
	if (node->type == NodeSection) return {};
	const auto section = static_cast<ShaderSection>(node->sectionIndex);
	if (column == 3) return section == ShaderSection::SpecializationConstants ? "default" : QString{};
	if (section == ShaderSection::StageSettings)
	{
		static const char* fields[] = {"version", "local_size_x", "local_size_y", "local_size_z"};
		return column == 2 ? QString::fromLatin1(fields[node->fieldIndex]) : QString{};
	}
	if (column == 2)
	{
		if (node->type == NodeStructMember) return {};
		if (section == ShaderSection::Attributes || section == ShaderSection::PassOutputs) return "location";
		if (section == ShaderSection::PushConstants) return "offset";
		if (section == ShaderSection::Uniforms || section == ShaderSection::UniformBuffers
			|| section == ShaderSection::StorageBuffers || section == ShaderSection::SpecializationConstants)
			return "binding";
		return {};
	}
	if (node->type == NodeStructDef)
		return column == 0 ? "name" : section == ShaderSection::StructDefs ? QString{} : "varName";
	return column == 0 ? "type" : "name";
}

QString ShaderStructModel::detailString(const Node* node, int column) const
{
	if (node->type == NodeSection || node->type == NodeStructMember) return {};
	const auto section = static_cast<ShaderSection>(node->sectionIndex);
	const int index = node->fieldIndex;
	if (section == ShaderSection::Attributes || section == ShaderSection::PassOutputs)
	{
		const auto& value = section == ShaderSection::Attributes ? m_struct->AB_list[index] : m_struct->pass_list[index];
		if (column == 2) return QString::number(value.location);
		return value.interpolation == Interp::Flat ? "flat" : value.interpolation == Interp::Noperspective ? "noperspective" : "smooth";
	}
	if (section == ShaderSection::Functions)
	{
		const auto& f = m_struct->func_list[index];
		return column == 2 ? QString::fromStdString(ShaderStruct::ParseArgs(f.args)) : QString{};
	}
	if (section == ShaderSection::PushConstants)
	{
		const auto& value = m_struct->push_constants[index];
		return column == 2 ? QString::number(value.offset)
			: QString::fromStdString(m_struct->push_constants_var) + " : " + QString::number(value.size) + " bytes";
	}
	if (section == ShaderSection::SpecializationConstants)
	{
		const auto& value = m_struct->spec_constants[index];
		return column == 2 ? QString::number(value.binding) : QString::number(value.defaultVal);
	}
	if (section == ShaderSection::StageSettings)
	{
		if (column == 3) return {};
		const unsigned values[] = {static_cast<unsigned>(m_struct->version), m_struct->local_size_x,
			m_struct->local_size_y, m_struct->local_size_z};
		return QString::number(values[index]);
	}
	std::string name;
	QString details;
	if (section == ShaderSection::UniformBuffers || section == ShaderSection::StorageBuffers
		|| section == ShaderSection::StructDefs)
	{
		const auto& value = getStruct(node->sectionIndex, index);
		if (column == 2) return section == ShaderSection::StructDefs ? QString{} : QString::number(value.binding);
		name = value.varName.empty() ? value.name : value.varName;
	}
	else if (section == ShaderSection::Inputs || section == ShaderSection::Outputs || section == ShaderSection::Uniforms)
	{
		const auto& value = getUniform(node->sectionIndex, index);
		if (column == 2) return value.binding >= 0 ? QString::number(value.binding) : QString{};
		name = value.name;
		details = QString::fromStdString(value.qualifiers + " " + value.imageFormat).trimmed();
		if (value.count != 1) details += QString(" [%1]").arg(value.count);
	}
	if (m_graph)
		for (const auto& declaration : m_graph->declarations)
			if (declaration.name == name || declaration.instance == name)
			{
				if (declaration.set >= 0) details += QString(" set=%1").arg(declaration.set);
				if (declaration.location >= 0) details += QString(" location=%1").arg(declaration.location);
				break;
			}
	return details.trimmed();
}

const S_Uniform& ShaderStructModel::getUniform(int sectionIndex, int fieldIndex) const
{
	static S_Uniform dummy;
	switch (static_cast<ShaderSection>(sectionIndex))
	{
		case ShaderSection::Inputs: return m_struct->input_list[fieldIndex];
		case ShaderSection::Outputs: return m_struct->output_list[fieldIndex];
		case ShaderSection::Uniforms: return m_struct->uniform_list[fieldIndex];
		default: return dummy;
	}
}

QString ShaderStructModel::sectionTitle(int sectionIndex) const
{
	auto& i18n = I18n::instance();
	switch (static_cast<ShaderSection>(sectionIndex))
	{
		case ShaderSection::Attributes: return i18n.translate("Attributes");
		case ShaderSection::PassOutputs: return i18n.translate("Pass Outputs");
		case ShaderSection::Inputs: return i18n.translate("Inputs");
		case ShaderSection::Outputs: return i18n.translate("Outputs");
		case ShaderSection::Uniforms: return i18n.translate("Uniforms");
		case ShaderSection::StructDefs: return i18n.translate("Struct Definitions");
		case ShaderSection::Functions: return i18n.translate("Functions");
		case ShaderSection::PushConstants: return i18n.translate("Push Constants");
		case ShaderSection::UniformBuffers: return i18n.translate("Uniform Buffers");
		case ShaderSection::StorageBuffers: return i18n.translate("Storage Buffers");
		case ShaderSection::SpecializationConstants: return i18n.translate("Specialization Constants");
		case ShaderSection::StageSettings: return i18n.translate("Stage Settings");
		default: return "";
	}
}

} // namespace neurus
