#include "shader/ShaderGraphTranslationInternal.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <set>
#include <stdexcept>

namespace neurus::shader_graph {
namespace {
const std::map<std::string, std::string> operations{
	{"Add", "Add"}, {"Sub", "Subtract"}, {"Mult", "Multiply"}, {"Div", "Divide"}, {"Mod", "Modulo"},
	{"Equal", "Equal"}, {"NonEqual", "Not Equal"}, {"Lt", "Less"}, {"Gt", "Greater"},
	{"Lte", "Less Equal"}, {"Gte", "Greater Equal"}, {"And", "And"}, {"Or", "Or"},
	{"Xor", "Xor"}, {"BitAnd", "Bit And"}, {"BitOr", "Bit Or"}, {"BitXor", "Bit Xor"},
	{"LShift", "Shift Left"}, {"RShift", "Shift Right"}};
}

namespace {
// GLSL spellings and glsl-lang 0.8.1 serialized enum names are not case conversions.
const std::map<std::string, std::string> builtinTypes{
	{"void", "Void"},
	{"bool", "Bool"},
	{"int", "Int"},
	{"uint", "UInt"},
	{"float", "Float"},
	{"double", "Double"},
	{"vec2", "Vec2"},
	{"vec3", "Vec3"},
	{"vec4", "Vec4"},
	{"dvec2", "DVec2"},
	{"dvec3", "DVec3"},
	{"dvec4", "DVec4"},
	{"bvec2", "BVec2"},
	{"bvec3", "BVec3"},
	{"bvec4", "BVec4"},
	{"ivec2", "IVec2"},
	{"ivec3", "IVec3"},
	{"ivec4", "IVec4"},
	{"uvec2", "UVec2"},
	{"uvec3", "UVec3"},
	{"uvec4", "UVec4"},
	{"mat2", "Mat2"},
	{"mat3", "Mat3"},
	{"mat4", "Mat4"},
	{"mat2x2", "Mat22"},
	{"mat2x3", "Mat23"},
	{"mat2x4", "Mat24"},
	{"mat3x2", "Mat32"},
	{"mat3x3", "Mat33"},
	{"mat3x4", "Mat34"},
	{"mat4x2", "Mat42"},
	{"mat4x3", "Mat43"},
	{"mat4x4", "Mat44"},
	{"dmat2", "DMat2"},
	{"dmat3", "DMat3"},
	{"dmat4", "DMat4"},
	{"dmat2x2", "DMat22"},
	{"dmat2x3", "DMat23"},
	{"dmat2x4", "DMat24"},
	{"dmat3x2", "DMat32"},
	{"dmat3x3", "DMat33"},
	{"dmat3x4", "DMat34"},
	{"dmat4x2", "DMat42"},
	{"dmat4x3", "DMat43"},
	{"dmat4x4", "DMat44"},
	{"sampler1D", "Sampler1D"},
	{"image1D", "Image1D"},
	{"sampler2D", "Sampler2D"},
	{"image2D", "Image2D"},
	{"sampler3D", "Sampler3D"},
	{"image3D", "Image3D"},
	{"samplerCube", "SamplerCube"},
	{"imageCube", "ImageCube"},
	{"sampler2DRect", "Sampler2DRect"},
	{"image2DRect", "Image2DRect"},
	{"sampler1DArray", "Sampler1DArray"},
	{"image1DArray", "Image1DArray"},
	{"sampler2DArray", "Sampler2DArray"},
	{"image2DArray", "Image2DArray"},
	{"samplerBuffer", "SamplerBuffer"},
	{"imageBuffer", "ImageBuffer"},
	{"sampler2DMS", "Sampler2DMs"},
	{"image2DMS", "Image2DMs"},
	{"sampler2DMSArray", "Sampler2DMsArray"},
	{"image2DMSArray", "Image2DMsArray"},
	{"samplerCubeArray", "SamplerCubeArray"},
	{"imageCubeArray", "ImageCubeArray"},
	{"sampler1DShadow", "Sampler1DShadow"},
	{"sampler2DShadow", "Sampler2DShadow"},
	{"sampler2DRectShadow", "Sampler2DRectShadow"},
	{"sampler1DArrayShadow", "Sampler1DArrayShadow"},
	{"sampler2DArrayShadow", "Sampler2DArrayShadow"},
	{"samplerCubeShadow", "SamplerCubeShadow"},
	{"samplerCubeArrayShadow", "SamplerCubeArrayShadow"},
	{"isampler1D", "ISampler1D"},
	{"iimage1D", "IImage1D"},
	{"isampler2D", "ISampler2D"},
	{"iimage2D", "IImage2D"},
	{"isampler3D", "ISampler3D"},
	{"iimage3D", "IImage3D"},
	{"isamplerCube", "ISamplerCube"},
	{"iimageCube", "IImageCube"},
	{"isampler2DRect", "ISampler2DRect"},
	{"iimage2DRect", "IImage2DRect"},
	{"isampler1DArray", "ISampler1DArray"},
	{"iimage1DArray", "IImage1DArray"},
	{"isampler2DArray", "ISampler2DArray"},
	{"iimage2DArray", "IImage2DArray"},
	{"isamplerBuffer", "ISamplerBuffer"},
	{"iimageBuffer", "IImageBuffer"},
	{"isampler2DMS", "ISampler2DMs"},
	{"iimage2DMS", "IImage2DMs"},
	{"isampler2DMSArray", "ISampler2DMsArray"},
	{"iimage2DMSArray", "IImage2DMsArray"},
	{"isamplerCubeArray", "ISamplerCubeArray"},
	{"iimageCubeArray", "IImageCubeArray"},
	{"atomic_uint", "AtomicUInt"},
	{"usampler1D", "USampler1D"},
	{"uimage1D", "UImage1D"},
	{"usampler2D", "USampler2D"},
	{"uimage2D", "UImage2D"},
	{"usampler3D", "USampler3D"},
	{"uimage3D", "UImage3D"},
	{"usamplerCube", "USamplerCube"},
	{"uimageCube", "UImageCube"},
	{"usampler2DRect", "USampler2DRect"},
	{"uimage2DRect", "UImage2DRect"},
	{"usampler1DArray", "USampler1DArray"},
	{"uimage1DArray", "UImage1DArray"},
	{"usampler2DArray", "USampler2DArray"},
	{"uimage2DArray", "UImage2DArray"},
	{"usamplerBuffer", "USamplerBuffer"},
	{"uimageBuffer", "UImageBuffer"},
	{"usampler2DMS", "USampler2DMs"},
	{"uimage2DMS", "UImage2DMs"},
	{"usampler2DMSArray", "USampler2DMsArray"},
	{"uimage2DMSArray", "UImage2DMsArray"},
	{"usamplerCubeArray", "USamplerCubeArray"},
	{"uimageCubeArray", "UImageCubeArray"},
	{"texture1D", "Texture1D"},
	{"texture2D", "Texture2D"},
	{"texture3D", "Texture3D"},
	{"textureCube", "TextureCube"},
	{"texture2DRect", "Texture2DRect"},
	{"texture1DArray", "Texture1DArray"},
	{"texture2DArray", "Texture2DArray"},
	{"textureBuffer", "TextureBuffer"},
	{"texture2DMS", "Texture2DMs"},
	{"texture2DMSArray", "Texture2DMsArray"},
	{"textureCubeArray", "TextureCubeArray"},
	{"itexture1D", "ITexture1D"},
	{"itexture2D", "ITexture2D"},
	{"itexture3D", "ITexture3D"},
	{"itextureCube", "ITextureCube"},
	{"itexture2DRect", "ITexture2DRect"},
	{"itexture1DArray", "ITexture1DArray"},
	{"itexture2DArray", "ITexture2DArray"},
	{"itextureBuffer", "ITextureBuffer"},
	{"itexture2DMS", "ITexture2DMs"},
	{"itexture2DMSArray", "ITexture2DMsArray"},
	{"itextureCubeArray", "ITextureCubeArray"},
	{"sampler", "Sampler"},
	{"samplerShadow", "SamplerShadow"},
	{"subpassInput", "SubpassInput"},
	{"isubpassInput", "ISubpassInput"},
	{"usubpassInput", "USubpassInput"},
	{"subpassInputMS", "SubpassInputMs"},
	{"isubpassInputMS", "ISubpassInputMs"},
	{"usubpassInputMS", "USubpassInputMs"}};

struct MatrixShape { int columns = 0, rows = 0; bool wide = false; };
MatrixShape matrixShape(const std::string& type)
{
	MatrixShape shape;
	shape.wide = type.starts_with("dmat");
	const std::size_t prefix = shape.wide ? 4 : 3;
	if (!type.starts_with(shape.wide ? "dmat" : "mat")) return {};
	const auto size = type.substr(prefix);
	if (size.empty() || size[0] < '2' || size[0] > '4') return {};
	shape.columns = size[0] - '0';
	if (size.size() == 1) shape.rows = shape.columns;
	else if (size.size() == 3 && size[1] == 'x' && size[2] >= '2' && size[2] <= '4')
		shape.rows = size[2] - '0';
	else return {};
	return shape;
}
std::string matrixType(int columns, int rows, bool wide)
{
	return std::string(wide ? "dmat" : "mat") + std::to_string(columns)
		+ (columns == rows ? "" : "x" + std::to_string(rows));
}
bool numeric(const std::string& type)
{
	const auto scalar = scalarType(type);
	return scalar == "int" || scalar == "uint" || scalar == "float" || scalar == "double";
}
bool floating(const std::string& type)
{
	return scalarType(type) == "float" || scalarType(type) == "double";
}
bool integral(const std::string& type)
{
	return scalarType(type) == "int" || scalarType(type) == "uint";
}
std::string commonScalar(const std::string& a, const std::string& b)
{
	if (!numeric(a) || !numeric(b)) throw std::invalid_argument("Numeric operands required");
	const auto x = scalarType(a), y = scalarType(b);
	if (x == "double" || y == "double") return "double";
	if (x == "float" || y == "float") return "float";
	if (x == "uint" || y == "uint") return "uint";
	return "int";
}
void require(bool valid, const std::string& message)
{
	if (!valid) throw std::invalid_argument(message);
}
}

std::string typeName(const Json& specifier)
{
	const auto& value = content(specifier);
	if (value.is_string())
	{
		const auto name = value.get<std::string>();
		for (const auto& [glsl, variant] : builtinTypes) if (variant == name) return glsl;
		return {};
	}
	if (!value.is_object()) return {};
	if (value.contains("TypeName")) return identifier(value.at("TypeName"));
	if (value.contains("Struct")) return identifier(content(value.at("Struct")).value("name", Json{}));
	if (value.contains("ty")) return typeName(value.at("ty"));
	if (value.contains("ty_type")) return typeName(value.at("ty_type"));
	return {};
}

Json typeSpecifier(const std::string& type)
{
	const auto found = builtinTypes.find(type);
	Json nonArray = found != builtinTypes.end() ? Json(found->second) : Json{{"TypeName", wrap(type)}};
	return wrap(Json{{"ty", wrap(nonArray)}, {"array_specifier", nullptr}});
}

Json declaration(const std::string& type, const std::string& name, const Json& initial)
{
	Json head = wrap(Json{{"ty", wrap(Json{{"qualifier", nullptr}, {"ty", typeSpecifier(type)}})},
		{"name", wrap(name)}, {"array_specifier", nullptr},
		{"initializer", initial.is_null() ? Json{} : wrap(Json{{"Simple", initial}})}});
	return wrap(Json{{"Declaration", wrap(Json{{"InitDeclaratorList",
		wrap(Json{{"head", head}, {"tail", Json::array()}})}})}});
}

int vectorSize(const std::string& type)
{
	for (const std::string prefix : {"vec", "ivec", "uvec", "bvec", "dvec"})
		if (type.starts_with(prefix) && type.size() == prefix.size() + 1
			&& type.back() >= '2' && type.back() <= '4') return type.back() - '0';
	return 1;
}

std::string scalarType(const std::string& type)
{
	if (isMatrix(type)) return type.starts_with("dmat") ? "double" : "float";
	if (vectorSize(type) == 1) return type;
	if (type.starts_with("ivec")) return "int";
	if (type.starts_with("uvec")) return "uint";
	if (type.starts_with("bvec")) return "bool";
	if (type.starts_with("dvec")) return "double";
	return "float";
}

std::string vectorType(const std::string& scalar, int count)
{
	require(count >= 1 && count <= 4 && (numeric(scalar) || scalar == "bool"), "Invalid vector type");
	if (count == 1) return scalar;
	const std::string prefix = scalar == "int" ? "i" : scalar == "uint" ? "u"
		: scalar == "bool" ? "b" : scalar == "double" ? "d" : "";
	return prefix + "vec" + std::to_string(count);
}

bool isMatrix(const std::string& type) { return matrixShape(type).columns != 0; }
bool assignable(const std::string& from, const std::string& to)
{
	if (from.empty() || to.empty()) return false;
	if (from == to) return true;
	if (isMatrix(from) || isMatrix(to))
	{
		const auto a = matrixShape(from), b = matrixShape(to);
		return a.columns && a.columns == b.columns && a.rows == b.rows && (!a.wide || b.wide);
	}
	if (vectorSize(from) != vectorSize(to) || !numeric(from) || !numeric(to)) return false;
	return commonScalar(from, to) == scalarType(to);
}

std::string swizzleType(const std::string& type, const std::string& mask, bool writable)
{
	const int count = vectorSize(type);
	if (count < 2 || mask.empty() || mask.size() > 4) throw std::invalid_argument("Invalid vector selection");
	std::string alphabet;
	for (const std::string candidate : {"xyzw", "rgba", "stpq"})
		if (candidate.find(mask.front()) != std::string::npos) alphabet = candidate;
	std::set<std::size_t> selected;
	for (char component : mask)
	{
		const auto index = alphabet.find(component);
		if (index == std::string::npos || index >= static_cast<std::size_t>(count)
			|| (writable && !selected.insert(index).second))
			throw std::invalid_argument("Invalid or repeated writable vector dimension");
	}
	return vectorType(scalarType(type), static_cast<int>(mask.size()));
}

std::string binaryName(const std::string& operation)
{
	const auto found = operations.find(operation);
	if (found == operations.end()) throw std::invalid_argument("Unsupported binary operation: " + operation);
	return found->second;
}
std::string binaryEnum(const std::string& operation)
{
	const std::map<std::string, std::string> symbols{{"+", "Add"}, {"-", "Sub"}, {"*", "Mult"}, {"/", "Div"},
		{"%", "Mod"}, {"==", "Equal"}, {"!=", "NonEqual"}, {"<", "Lt"}, {">", "Gt"}, {"<=", "Lte"},
		{">=", "Gte"}, {"&&", "And"}, {"||", "Or"}, {"^^", "Xor"}, {"&", "BitAnd"}, {"|", "BitOr"},
		{"^", "BitXor"}, {"<<", "LShift"}, {">>", "RShift"}};
	if (const auto found = symbols.find(operation); found != symbols.end()) return found->second;
	for (const auto& [key, value] : operations) if (value == operation || key == operation) return key;
	throw std::invalid_argument("Unsupported binary operation: " + operation);
}

std::string binaryType(const std::string& operation, const std::string& a, const std::string& b)
{
	const auto op = binaryEnum(operation);
	if (op == "And" || op == "Or" || op == "Xor")
	{
		require(a == "bool" && b == "bool", "Boolean operation requires bool operands");
		return "bool";
	}
	if (op == "Equal" || op == "NonEqual" || op == "Lt" || op == "Gt" || op == "Lte" || op == "Gte")
	{
		require(assignable(a, b) || assignable(b, a), "Comparison operand types differ");
		if (op != "Equal" && op != "NonEqual")
			require(numeric(a) && numeric(b) && vectorSize(a) == 1 && vectorSize(b) == 1
				&& !isMatrix(a) && !isMatrix(b), "Ordered comparison requires numeric scalars");
		return "bool";
	}
	if (op == "LShift" || op == "RShift")
	{
		require(integral(a) && integral(b) && (vectorSize(b) == 1 || vectorSize(a) == vectorSize(b)),
			"Shift operands require compatible integer shapes");
		return a;
	}
	if (op == "Mod" || op == "BitAnd" || op == "BitOr" || op == "BitXor")
		require(integral(a) && integral(b), "Integer operation requires integer operands");
	require(numeric(a) && numeric(b), "Arithmetic requires numeric operands");
	const auto scalar = commonScalar(a, b);
	if (isMatrix(a) || isMatrix(b))
	{
		const auto x = matrixShape(a), y = matrixShape(b);
		if (op == "Mult" && x.columns && y.columns)
		{
			require(x.columns == y.rows, "Matrix multiplication dimensions do not match");
			return matrixType(y.columns, x.rows, scalar == "double");
		}
		if (op == "Mult" && x.columns && vectorSize(b) > 1)
		{
			require(x.columns == vectorSize(b), "Matrix/vector multiplication dimensions do not match");
			return vectorType(scalar, x.rows);
		}
		if (op == "Mult" && y.columns && vectorSize(a) > 1)
		{
			require(y.rows == vectorSize(a), "Vector/matrix multiplication dimensions do not match");
			return vectorType(scalar, y.columns);
		}
		require((op == "Add" || op == "Sub" || op == "Mult" || op == "Div")
			&& ((x.columns && y.columns && x.columns == y.columns && x.rows == y.rows)
				|| (x.columns && !y.columns && vectorSize(b) == 1)
				|| (y.columns && !x.columns && vectorSize(a) == 1)), "Incompatible matrix operands");
		const auto shape = x.columns ? x : y;
		return matrixType(shape.columns, shape.rows, scalar == "double");
	}
	const int x = vectorSize(a), y = vectorSize(b);
	require(x == y || x == 1 || y == 1, "Arithmetic vector dimensions do not match");
	return vectorType(scalar, std::max(x, y));
}

std::string callType(const std::string& name, const std::vector<std::string>& arguments)
{
	const auto arity = [&](std::size_t count) { require(arguments.size() == count, name + ": wrong argument count"); };
	const auto plainNumeric = [](const std::string& type) { return numeric(type) && !isMatrix(type); };
	const auto same = [&](std::size_t count, bool floatOnly = true) {
		arity(count);
		for (const auto& type : arguments)
			require(type == arguments[0] && !isMatrix(type) && (floatOnly ? floating(type) : numeric(type)),
				name + ": incompatible argument types");
	};
	const auto shaped = [&](const std::string& value, const std::string& other) {
		return scalarType(value) == scalarType(other) && !isMatrix(other)
			&& (value == other || vectorSize(other) == 1);
	};
	const bool constructor = name == "float" || name == "double" || name == "int" || name == "uint"
		|| name == "bool" || vectorSize(name) > 1 || isMatrix(name);
	if (constructor)
	{
		require(!arguments.empty(), "A constructor requires arguments");
		for (const auto& type : arguments)
			require(numeric(type) || scalarType(type) == "bool", "Invalid constructor argument");
		if (!isMatrix(name) && vectorSize(name) == 1)
		{
			arity(1);
			require(!isMatrix(arguments[0]), "Scalar cannot be constructed from a matrix");
			return name;
		}
		if (arguments.size() == 1 && (vectorSize(arguments[0]) == 1 || isMatrix(arguments[0])))
		{
			require(isMatrix(name) || !isMatrix(arguments[0]), "Vector cannot be constructed from a matrix");
			return name;
		}
		const auto shape = matrixShape(name);
		const int needed = shape.columns ? shape.columns * shape.rows : vectorSize(name);
		int supplied = 0;
		for (const auto& type : arguments)
		{
			require(!isMatrix(type) && supplied < needed, "Too many constructor components");
			supplied += vectorSize(type);
		}
		require(supplied >= needed, "Too few constructor components");
		return name;
	}
	require(!arguments.empty(), "Unknown function signature: " + name);
	const auto& first = arguments[0];
	if (name == "transpose" || name == "inverse" || name == "determinant")
	{
		arity(1);
		const auto shape = matrixShape(first);
		require(shape.columns != 0, name + " requires a matrix");
		if (name == "transpose") return matrixType(shape.rows, shape.columns, shape.wide);
		require(shape.rows == shape.columns, name + " requires a square matrix");
		return name == "determinant" ? scalarType(first) : first;
	}
	if (name == "matrixCompMult")
	{
		arity(2);
		require(isMatrix(first) && arguments[1] == first, "matrixCompMult requires equal matrix types");
		return first;
	}
	if (name == "outerProduct")
	{
		arity(2);
		require(vectorSize(first) > 1 && vectorSize(arguments[1]) > 1 && floating(first)
			&& scalarType(first) == scalarType(arguments[1]), "outerProduct requires floating vectors");
		return matrixType(vectorSize(arguments[1]), vectorSize(first), scalarType(first) == "double");
	}
	if (name == "dot" || name == "distance" || name == "length")
	{
		same(name == "length" ? 1 : 2);
		require(vectorSize(first) > 1, name + " requires vectors");
		return scalarType(first);
	}
	if (name == "cross")
	{
		same(2);
		require(vectorSize(first) == 3, "cross requires three-dimensional vectors");
		return first;
	}
	if (name == "reflect" || name == "faceforward")
	{
		same(name == "reflect" ? 2 : 3);
		require(vectorSize(first) > 1, name + " requires vectors");
		return first;
	}
	if (name == "refract")
	{
		arity(3);
		require(floating(first) && vectorSize(first) > 1 && first == arguments[1]
			&& scalarType(first) == arguments[2], "refract requires matching floating vectors and scalar eta");
		return first;
	}
	if (name == "any" || name == "all" || name == "not")
	{
		arity(1);
		require(vectorSize(first) > 1 && scalarType(first) == "bool", name + " requires a boolean vector");
		return name == "not" ? first : "bool";
	}
	if (name == "isnan" || name == "isinf")
	{
		same(1);
		return vectorType("bool", vectorSize(first));
	}
	if (name == "lessThan" || name == "greaterThan" || name == "lessThanEqual"
		|| name == "greaterThanEqual" || name == "equal" || name == "notEqual")
	{
		arity(2);
		require(first == arguments[1] && vectorSize(first) > 1
			&& (plainNumeric(first) || ((name == "equal" || name == "notEqual") && scalarType(first) == "bool")),
			name + " requires matching vectors");
		return vectorType("bool", vectorSize(first));
	}
	if (name == "imageSize" || name == "textureSize")
	{
		const bool image = name == "imageSize";
		require(first.find(image ? "image" : "sampler") != std::string::npos, name + " requires a resource");
		const bool lod = !image && first.find("MS") == std::string::npos
			&& first.find("Rect") == std::string::npos && first.find("Buffer") == std::string::npos;
		arity(lod ? 2 : 1);
		if (lod) require(arguments[1] == "int", "Texture level must be int");
		int dimensions = first.find("3D") != std::string::npos ? 3
			: first.find("1D") != std::string::npos || first.find("Buffer") != std::string::npos ? 1 : 2;
		if (first.find("Array") != std::string::npos) ++dimensions;
		return vectorType("int", dimensions);
	}
	if (name == "texture" || name == "textureLod" || name == "texelFetch" || name == "textureGrad" || name == "imageLoad")
	{
		const bool image = name == "imageLoad";
		require(first.find(image ? "image" : "sampler") != std::string::npos, name + " requires a resource");
		const bool shadow = first.find("Shadow") != std::string::npos;
		const bool cubeArrayShadow = first.find("CubeArrayShadow") != std::string::npos;
		const bool array = first.find("Array") != std::string::npos;
		const int spatial = first.find("Cube") != std::string::npos || first.find("3D") != std::string::npos ? 3
			: first.find("1D") != std::string::npos || first.find("Buffer") != std::string::npos ? 1 : 2;
		const int dimensions = spatial + (array ? 1 : 0);
		if (name == "texture")
		{
			require(first.find("MS") == std::string::npos && first.find("Buffer") == std::string::npos,
				"texture requires a sampleable resource");
			require(arguments.size() == (cubeArrayShadow ? 3u : 2u)
				|| arguments.size() == (cubeArrayShadow ? 4u : 3u), "texture expects coordinates and optional bias");
		}
		else if (name == "textureGrad") arity(4);
		else if (name == "imageLoad") arity(first.find("MS") != std::string::npos ? 3 : 2);
		else if (name == "texelFetch") arity(first.find("Buffer") != std::string::npos || first.find("Rect") != std::string::npos ? 2 : 3);
		else arity(3);
		const auto coordinateType = vectorType(image || name == "texelFetch" ? "int" : "float",
			dimensions + (shadow && !cubeArrayShadow ? 1 : 0));
		require(arguments[1] == coordinateType, name + ": wrong coordinate type");
		if (cubeArrayShadow && name == "texture") require(arguments[2] == "float", "Shadow comparison must be float");
		if (name == "texture" && arguments.size() == (cubeArrayShadow ? 4u : 3u))
			require(arguments.back() == "float", "Texture bias must be float");
		if (name == "textureLod") require(arguments[2] == "float", "Texture LOD must be float");
		if (name == "texelFetch" && arguments.size() == 3) require(arguments[2] == "int", "Fetch level must be int");
		if (image && arguments.size() == 3) require(arguments[2] == "int", "Image sample must be int");
		if (name == "textureGrad")
		{
			const auto gradientType = vectorType("float", spatial);
			require(arguments[2] == gradientType && arguments[3] == gradientType,
				"Texture gradients have the wrong shape");
		}
		if (first.find("Shadow") != std::string::npos) return "float";
		return first.starts_with("iimage") || first.starts_with("isampler") ? "ivec4"
			: first.starts_with('u') ? "uvec4" : "vec4";
	}
	const std::map<std::string, std::pair<std::string, std::string>> packing{
		{"unpackUnorm4x8", {"uint", "vec4"}}, {"unpackSnorm4x8", {"uint", "vec4"}},
		{"unpackHalf2x16", {"uint", "vec2"}}, {"unpackUnorm2x16", {"uint", "vec2"}},
		{"unpackSnorm2x16", {"uint", "vec2"}}, {"unpackDouble2x32", {"double", "uvec2"}},
		{"packUnorm4x8", {"vec4", "uint"}}, {"packSnorm4x8", {"vec4", "uint"}},
		{"packHalf2x16", {"vec2", "uint"}}, {"packUnorm2x16", {"vec2", "uint"}},
		{"packSnorm2x16", {"vec2", "uint"}}, {"packDouble2x32", {"uvec2", "double"}}};
	if (const auto found = packing.find(name); found != packing.end())
	{
		arity(1);
		require(first == found->second.first, name + ": wrong argument type");
		return found->second.second;
	}
	if (name == "floatBitsToUint" || name == "floatBitsToInt" || name == "uintBitsToFloat" || name == "intBitsToFloat")
	{
		arity(1);
		const auto scalar = name.starts_with("float") ? "float" : name.starts_with("uint") ? "uint" : "int";
		require(!isMatrix(first) && scalarType(first) == scalar, name + ": wrong argument type");
		return vectorType(name == "floatBitsToUint" ? "uint" : name == "floatBitsToInt" ? "int" : "float", vectorSize(first));
	}
	if (name == "min" || name == "max" || name == "mod" || name == "clamp")
	{
		arity(name == "clamp" ? 3 : 2);
		require(plainNumeric(first) && (name != "mod" || floating(first)), name + " requires numeric values");
		for (std::size_t i = 1; i < arguments.size(); ++i)
			require(shaped(first, arguments[i]), name + ": incompatible bounds");
		if (name == "clamp") require(arguments[1] == arguments[2], "clamp bounds must have matching types");
		return first;
	}
	if (name == "step" || name == "smoothstep")
	{
		arity(name == "step" ? 2 : 3);
		const auto& value = arguments.back();
		require(!isMatrix(value) && floating(value) && shaped(value, first), name + ": incompatible edge");
		if (name == "smoothstep") require(first == arguments[1], "smoothstep edges must have matching types");
		return value;
	}
	if (name == "mix")
	{
		arity(3);
		require(first == arguments[1] && !isMatrix(first), "mix values must have matching types");
		const auto& weight = arguments[2];
		const bool boolean = scalarType(weight) == "bool" && vectorSize(weight) == vectorSize(first);
		require((boolean && (numeric(first) || scalarType(first) == "bool"))
			|| (floating(first) && shaped(first, weight)), "mix requires a matching selector or floating weight");
		return first;
	}
	if (name == "abs" || name == "sign")
	{
		same(1, false);
		require(scalarType(first) != "uint", name + " does not accept unsigned values");
		return first;
	}
	if (name == "pow" || name == "atan") { same(name == "atan" && arguments.size() == 1 ? 1 : 2); return first; }
	static const std::set<std::string> unary{"normalize", "floor", "ceil", "round", "roundEven", "trunc", "fract",
		"exp", "exp2", "log", "log2", "sqrt", "inversesqrt", "sin", "cos", "tan", "asin", "acos",
		"sinh", "cosh", "tanh", "asinh", "acosh", "atanh", "radians", "degrees", "dFdx", "dFdy", "fwidth"};
	if (unary.contains(name))
	{
		same(1);
		if (name == "normalize") require(vectorSize(first) > 1, "normalize requires a vector");
		return first;
	}
	throw std::invalid_argument("Function has no verified graph signature: " + name);
}

Json literal(const std::string& type, const std::string& value)
{
	if (vectorSize(type) > 1 || isMatrix(type))
	{
		Json arguments = Json::array();
		std::size_t begin = 0;
		do
		{
			const auto comma = value.find(',', begin);
			auto component = value.substr(begin, comma == std::string::npos ? comma : comma - begin);
			const auto first = component.find_first_not_of(" \t\r\n");
			if (first == std::string::npos) throw std::invalid_argument("Empty constant component");
			component = component.substr(first, component.find_last_not_of(" \t\r\n") - first + 1);
			arguments.push_back(literal(scalarType(type), component));
			if (comma == std::string::npos) break;
			begin = comma + 1;
		} while (true);
		const auto shape = matrixShape(type);
		const auto count = isMatrix(type) ? shape.columns * shape.rows : vectorSize(type);
		if (arguments.size() != 1 && arguments.size() != static_cast<std::size_t>(count))
			throw std::invalid_argument("Constant requires one scalar or all components in column-major order");
		return wrap(Json{{"FunCall", Json::array({wrap(Json{{"TypeSpecifier", typeSpecifier(type)}}), arguments})}});
	}
	std::size_t end = 0;
	if (type == "bool")
	{
		if (value != "true" && value != "false") throw std::invalid_argument("Boolean literal must be true or false");
		return wrap(Json{{"BoolConst", value == "true"}});
	}
	if (type == "int")
	{
		const auto result = std::stoll(value, &end);
		if (end != value.size() || result < INT32_MIN || result > INT32_MAX) throw std::invalid_argument("Invalid int literal");
		return wrap(Json{{"IntConst", result}});
	}
	if (type == "uint")
	{
		const auto result = std::stoull(value, &end);
		if (value.starts_with('-') || end != value.size() || result > UINT32_MAX) throw std::invalid_argument("Invalid uint literal");
		return wrap(Json{{"UIntConst", result}});
	}
	if (type == "float" || type == "double")
	{
		const auto result = std::stod(value, &end);
		if (end != value.size() || !std::isfinite(result)
			|| (type == "float" && std::abs(result) > std::numeric_limits<float>::max()))
			throw std::invalid_argument("Invalid floating point literal");
		return wrap(Json{{type == "float" ? "FloatConst" : "DoubleConst", result}});
	}
	throw std::invalid_argument("Use Make Struct or an input node for non-numeric values");
}
} // namespace neurus::shader_graph
