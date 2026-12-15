#include "pch.h"
#include "version.h"

#include <GLTFSDK/GLTF.h>
#include <GLTFSDK/GLTFResourceReader.h>
#include <GLTFSDK/GLBResourceReader.h>
#include <GLTFSDK/GLTFResourceWriter.h>
#include <GLTFSDK/GLBResourceWriter.h>
#include <GLTFSDK/IStreamReader.h>
#include <GLTFSDK/IStreamWriter.h>
#include <GLTFSDK/Deserialize.h>
#include <GLTFSDK/Serialize.h>
#include <GLTFSDK/MeshPrimitiveUtils.h>
#include <GLTFSDK/RapidJsonUtils.h>

#include <meshoptimizer.h>

#if __EMSCRIPTEN__
#include <filesystem>
namespace fs = std::__fs::filesystem;
#else
#if ((defined(_MSVC_LANG) && _MSVC_LANG >= 201703L) || __cplusplus >= 201703L)
#include <filesystem>
namespace fs = std::filesystem;
#elif ((defined(_MSVC_LANG) && _MSVC_LANG >= 201402L) || __cplusplus >= 201402L)
#include <experimental/filesystem>
namespace fs = std::experimental::filesystem;
#else
#error "Unsupported C++ standard"
#endif
#endif

#include <algorithm>
#include <cfloat>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <numeric>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

using namespace Microsoft::glTF;

TCHAR g_szInFile[_MAX_PATH];
TCHAR g_szOutFile[_MAX_PATH];

namespace
{
	//--------------------------------------------------------------------------
	// LOD生成の設定
	//--------------------------------------------------------------------------
	struct LodLevelSetting
	{
		float  ratio;       // 元の三角形数に対する目標比率
		float  maxError;    // 許容誤差 (メッシュサイズに対する相対値, meshopt_simplifyのtarget_error)
		double coverage;    // 画面占有率がこれを下回るとこのLODに切り替わる (MSFT_screencoverage)
	};

	struct LodSettings
	{
		// LOD1, LOD2, ... の設定 (coverageは降順にすること)
		std::vector<LodLevelSetting> levels = {
			{ 0.50f, 0.02f, 0.25 },
			{ 0.25f, 0.05f, 0.10 },
			{ 0.10f, 0.20f, 0.03 },
		};

		// 前のLODからインデックス数がこの比率を下回らなければ、それ以降のLODは作らない
		float minReduction = 0.9f;

		// trueなら開いた境界(他プリミティブとの継ぎ目)を動かさない (ひび割れ防止、ただし削減率は下がる)
		bool lockBorder = false;

		// 最後のLODを使う画面占有率の下限 (0 = カリングしない)
		double cullCoverage = 0.0;

		// 0以外なら確認用モード: LODを追加せず、各ノードのメッシュをこのLODレベルに差し替える
		size_t previewLevel = 0;

		// trueならglTF-ToolkitでDraco圧縮できる形に直す (--draco-ready, 別名 --separate-vertices)。
		// Toolkitはプリミティブ毎に頂点とインデックスをまとめて符号化するので、次のものがあると失敗するか壊れた結果になる:
		//   - 複数のプリミティブが共有するaccessor → プリミティブ毎に使う頂点だけを専用のaccessorにコピーする
		//   - 縮退した三角形しかないプリミティブ (Dracoが縮退三角形を除くと面がなくなる) → 縮退三角形を除き、空になれば削除
		//   - インデックスのないプリミティブ、triangle strip/fan → 三角形リストのインデックスにする
		// LODメッシュも同じ形で作る
		bool dracoReady = false;

		// trueならLODを追加しない (--draco-ready の前処理だけを行う)
		bool noLod = false;
	};

	//--------------------------------------------------------------------------
	// コマンドライン引数
	//--------------------------------------------------------------------------
	void PrintUsage()
	{
		const LodSettings def;
		std::wcerr <<
			L"mdklod " _CRT_WIDE(MDKLOD_VERSION_STRING) L"\n"
			L"Usage: mdklod <input.gltf|glb> <output.gltf|glb> [options]\n"
			L"\n"
			L"Options:\n"
			L"  --lod <ratio>,<error>,<coverage>\n"
			L"        Add one LOD level (LOD1 first; repeat for more levels).\n"
			L"        If given at least once, the default LOD levels are not used.\n"
			L"          ratio    : target triangle ratio to the original mesh (0 < ratio < 1, descending)\n"
			L"          error    : max error relative to the mesh size (>= 0)\n"
			L"          coverage : switch to this LOD below this screen coverage (0 < coverage <= 1, descending)\n"
			L"  --min-reduction <value>\n"
			L"        Stop generating further LODs when index count / previous LOD's > value\n"
			L"        (0 < value <= 1, default " << def.minReduction << L")\n"
			L"  --lock-border\n"
			L"        Keep open borders fixed (avoids cracks at seams, lower reduction)\n"
			L"  --cull <coverage>\n"
			L"        Do not draw below this screen coverage (default 0 = never cull)\n"
			L"  --preview <level>\n"
			L"        Quality check mode: do not add MSFT_lod, replace each node's mesh\n"
			L"        with the mesh of the given LOD level (1 = LOD1, ...)\n"
			L"  --draco-ready (alias: --separate-vertices)\n"
			L"        Make the output compressible with glTF-Toolkit (-compress-meshes):\n"
			L"        give each primitive its own accessors with only the vertices it uses,\n"
			L"        remove degenerate triangles (and primitives/meshes left empty),\n"
			L"        convert non-indexed primitives and triangle strips/fans to indexed triangle lists,\n"
			L"        and remove data no longer used. Applies to the original meshes and the LOD meshes\n"
			L"  --no-lod\n"
			L"        Do not add LODs; only do the --draco-ready processing (requires --draco-ready)\n"
			L"  -h, --help\n"
			L"        Show this help\n"
			L"\n"
			L"Default LODs:";
		for (const auto& l : def.levels)
		{
			std::wcerr << L" --lod " << l.ratio << L"," << l.maxError << L"," << l.coverage;
		}
		std::wcerr << L"\n";
	}

	// 数値を厳密に解析する (末尾に余計な文字があればエラー)
	double ParseNumber(const std::wstring& text, const wchar_t* what)
	{
		size_t pos = 0;
		double value = 0.0;
		try
		{
			value = std::stod(text, &pos);
		}
		catch (const std::exception&)
		{
			pos = 0;
		}
		if (pos == 0 || pos != text.size())
		{
			throw std::invalid_argument("invalid number for " + fs::path(what).u8string() + ": " + fs::path(text).u8string());
		}
		return value;
	}

	LodLevelSetting ParseLodLevel(const std::wstring& text)
	{
		std::vector<std::wstring> parts;
		std::wstringstream ss(text);
		std::wstring part;
		while (std::getline(ss, part, L','))
		{
			parts.push_back(part);
		}
		if (parts.size() != 3)
		{
			throw std::invalid_argument("--lod requires <ratio>,<error>,<coverage>: " + fs::path(text).u8string());
		}

		LodLevelSetting level;
		level.ratio = static_cast<float>(ParseNumber(parts[0], L"ratio"));
		level.maxError = static_cast<float>(ParseNumber(parts[1], L"error"));
		level.coverage = ParseNumber(parts[2], L"coverage");
		return level;
	}

	void ValidateSettings(const LodSettings& s)
	{
		if (s.levels.empty())
		{
			throw std::invalid_argument("no LOD level specified");
		}
		for (size_t i = 0; i < s.levels.size(); ++i)
		{
			const auto& l = s.levels[i];
			const std::string name = "LOD" + std::to_string(i + 1);
			if (!(l.ratio > 0.0f && l.ratio < 1.0f))
			{
				throw std::invalid_argument(name + ": ratio must be in (0, 1)");
			}
			if (!(l.maxError >= 0.0f))
			{
				throw std::invalid_argument(name + ": error must be >= 0");
			}
			if (!(l.coverage > 0.0 && l.coverage <= 1.0))
			{
				throw std::invalid_argument(name + ": coverage must be in (0, 1]");
			}
			if (i > 0 && !(l.ratio < s.levels[i - 1].ratio))
			{
				throw std::invalid_argument(name + ": ratio must be smaller than the previous LOD");
			}
			if (i > 0 && !(l.coverage < s.levels[i - 1].coverage))
			{
				throw std::invalid_argument(name + ": coverage must be smaller than the previous LOD");
			}
		}
		if (!(s.minReduction > 0.0f && s.minReduction <= 1.0f))
		{
			throw std::invalid_argument("--min-reduction must be in (0, 1]");
		}
		if (!(s.cullCoverage >= 0.0 && s.cullCoverage < s.levels.back().coverage))
		{
			throw std::invalid_argument("--cull must be >= 0 and smaller than the last LOD coverage");
		}
		if (s.previewLevel > s.levels.size())
		{
			throw std::invalid_argument("--preview must be in [1, " + std::to_string(s.levels.size()) + "]");
		}
	}

	// argv[3]以降のオプションを解析する。ヘルプ表示時はfalseを返す
	bool ParseOptions(int argc, _TCHAR* argv[], int first, LodSettings& settings)
	{
		std::vector<LodLevelSetting> levels;

		for (int i = first; i < argc; ++i)
		{
			const std::wstring arg = argv[i];
			auto nextValue = [&]() -> std::wstring
			{
				if (i + 1 >= argc)
				{
					throw std::invalid_argument(fs::path(arg).u8string() + " requires a value");
				}
				return argv[++i];
			};

			if (arg == L"-h" || arg == L"--help")
			{
				return false;
			}
			else if (arg == L"--lod")
			{
				levels.push_back(ParseLodLevel(nextValue()));
			}
			else if (arg == L"--min-reduction")
			{
				settings.minReduction = static_cast<float>(ParseNumber(nextValue(), L"--min-reduction"));
			}
			else if (arg == L"--lock-border")
			{
				settings.lockBorder = true;
			}
			else if (arg == L"--cull")
			{
				settings.cullCoverage = ParseNumber(nextValue(), L"--cull");
			}
			else if (arg == L"--preview")
			{
				const double level = ParseNumber(nextValue(), L"--preview");
				if (!(level >= 1.0 && level <= 1000.0 && level == static_cast<double>(static_cast<size_t>(level))))
				{
					throw std::invalid_argument("--preview must be an integer >= 1");
				}
				settings.previewLevel = static_cast<size_t>(level);
			}
			else if (arg == L"--draco-ready" || arg == L"--separate-vertices")
			{
				settings.dracoReady = true;
			}
			else if (arg == L"--no-lod")
			{
				settings.noLod = true;
			}
			else
			{
				throw std::invalid_argument("unknown option: " + fs::path(arg).u8string());
			}
		}

		if (settings.noLod)
		{
			if (!settings.dracoReady)
			{
				throw std::invalid_argument("--no-lod requires --draco-ready (otherwise there is nothing to do)");
			}
			if (!levels.empty() || settings.previewLevel > 0)
			{
				throw std::invalid_argument("--no-lod cannot be used with --lod or --preview");
			}
		}

		if (!levels.empty())
		{
			settings.levels = std::move(levels);
		}
		ValidateSettings(settings);
		return true;
	}

	void PrintSettings(const LodSettings& s)
	{
		if (s.noLod)
		{
			std::cout << "LOD settings: no LOD (--no-lod)\n";
			std::cout << "  draco-ready=on\n";
			return;
		}
		std::cout << "LOD settings:\n";
		for (size_t i = 0; i < s.levels.size(); ++i)
		{
			const auto& l = s.levels[i];
			std::cout << "  LOD" << (i + 1) << ": ratio=" << l.ratio << " error=" << l.maxError << " coverage=" << l.coverage << "\n";
		}
		std::cout << "  min-reduction=" << s.minReduction
			<< " lock-border=" << (s.lockBorder ? "on" : "off")
			<< " cull=" << s.cullCoverage
			<< " draco-ready=" << (s.dracoReady ? "on" : "off") << "\n";
		if (s.previewLevel > 0)
		{
			std::cout << "  preview: LOD" << s.previewLevel << " only (MSFT_lod is not added)\n";
		}
	}

	//--------------------------------------------------------------------------
	// ファイル入出力
	//--------------------------------------------------------------------------

	// 入力側: glTF内の相対URIを入力ファイルのフォルダ基準で開く
	class StreamReader : public IStreamReader
	{
	public:
		StreamReader(fs::path pathBase) : m_pathBase(std::move(pathBase)) {}

		std::shared_ptr<std::istream> GetInputStream(const std::string& filename) const override
		{
			auto streamPath = m_pathBase / fs::u8path(filename);
			auto stream = std::make_shared<std::ifstream>(streamPath, std::ios_base::binary);
			if (!stream || !(*stream))
			{
				throw std::runtime_error("Unable to create a valid input stream for uri: " + filename);
			}
			return stream;
		}

	private:
		fs::path m_pathBase;
	};

	// 出力側: 出力ファイルのフォルダ基準で書き出す
	class StreamWriter : public IStreamWriter
	{
	public:
		StreamWriter(fs::path pathBase) : m_pathBase(std::move(pathBase)) {}

		std::shared_ptr<std::ostream> GetOutputStream(const std::string& filename) const override
		{
			auto streamPath = m_pathBase / fs::u8path(filename);
			auto stream = std::make_shared<std::ofstream>(streamPath, std::ios_base::binary);
			if (!stream || !(*stream))
			{
				throw std::runtime_error("Unable to create a valid output stream for uri: " + filename);
			}
			return stream;
		}

	private:
		fs::path m_pathBase;
	};

	bool IsGlb(const fs::path& path)
	{
		std::wstring ext = path.extension().wstring();
		return _wcsicmp(ext.c_str(), L".glb") == 0;
	}

	// glTF/GLBを読み込み、ドキュメントとリソースリーダーを返す
	Document LoadDocument(const fs::path& path, std::unique_ptr<GLTFResourceReader>& outReader)
	{
		auto streamReader = std::make_shared<StreamReader>(path.parent_path());
		const std::string fileName = path.filename().u8string();

		std::string manifest;
		if (IsGlb(path))
		{
			auto glbStream = streamReader->GetInputStream(fileName);
			auto glbReader = std::make_unique<GLBResourceReader>(streamReader, std::move(glbStream));
			manifest = glbReader->GetJson();
			outReader = std::move(glbReader);
		}
		else
		{
			auto gltfStream = streamReader->GetInputStream(fileName);
			manifest.assign(std::istreambuf_iterator<char>(*gltfStream), std::istreambuf_iterator<char>());
			outReader = std::make_unique<GLTFResourceReader>(streamReader);
		}

		return Deserialize(manifest);
	}

	//--------------------------------------------------------------------------
	// 出力バイナリ (全データを1つのbufferにまとめる)
	//--------------------------------------------------------------------------
	struct BinaryBuilder
	{
		std::string bufferId;
		std::vector<uint8_t> blob;

		// 4バイト境界に揃えてデータを追加し、新しいbufferViewを返す
		BufferView Append(const void* data, size_t byteLength)
		{
			blob.resize((blob.size() + 3U) & ~size_t(3U), 0);

			BufferView view;
			view.bufferId = bufferId;
			view.byteOffset = blob.size();
			view.byteLength = byteLength;

			const uint8_t* p = static_cast<const uint8_t*>(data);
			blob.insert(blob.end(), p, p + byteLength);
			return view;
		}
	};

	// 全bufferViewの内容を1つのバイナリに詰め直す。
	// bufferViewのIDと順序はそのまま保つので、accessor等の参照は変更不要。
	void RepackBuffers(Document& document, const GLTFResourceReader& reader, BinaryBuilder& bin)
	{
		std::vector<BufferView> newViews;
		newViews.reserve(document.bufferViews.Size());

		for (const auto& bufferView : document.bufferViews.Elements())
		{
			std::vector<uint8_t> data = reader.ReadBinaryData<uint8_t>(document, bufferView);

			BufferView placed = bin.Append(data.data(), data.size());
			BufferView newView = bufferView;
			newView.bufferId = placed.bufferId;
			newView.byteOffset = placed.byteOffset;
			newView.byteLength = placed.byteLength;
			newViews.push_back(std::move(newView));
		}

		for (auto& view : newViews)
		{
			document.bufferViews.Replace(std::move(view));
		}
	}

	// インデックス配列をbufferView+accessorとして追加し、accessorのIDを返す
	std::string AddIndexAccessor(Document& document, BinaryBuilder& bin, const std::vector<uint32_t>& indices, size_t vertexCount)
	{
		BufferView view;
		ComponentType componentType;

		if (vertexCount <= 0xFFFF)
		{
			std::vector<uint16_t> idx16(indices.begin(), indices.end());
			view = bin.Append(idx16.data(), idx16.size() * sizeof(uint16_t));
			componentType = COMPONENT_UNSIGNED_SHORT;
		}
		else
		{
			view = bin.Append(indices.data(), indices.size() * sizeof(uint32_t));
			componentType = COMPONENT_UNSIGNED_INT;
		}
		view.target = BufferViewTarget::ELEMENT_ARRAY_BUFFER;
		const std::string viewId = document.bufferViews.Append(std::move(view), AppendIdPolicy::GenerateOnEmpty).id;

		Accessor accessor;
		accessor.bufferViewId = viewId;
		accessor.byteOffset = 0;
		accessor.componentType = componentType;
		accessor.count = indices.size();
		accessor.type = TYPE_SCALAR;
		return document.accessors.Append(std::move(accessor), AppendIdPolicy::GenerateOnEmpty).id;
	}

	//--------------------------------------------------------------------------
	// 頂点データのコピー (--draco-ready)
	//--------------------------------------------------------------------------

	// 頂点属性accessorの内容。bufferViewは詰め直しで元バッファを指さなくなるので、その前に読んでおく
	struct VertexAttribute
	{
		AccessorType type = TYPE_UNKNOWN;
		ComponentType componentType = COMPONENT_UNKNOWN;
		bool normalized = false;
		bool hasMinMax = false;        // 元accessorがmin/maxを持っていたか (POSITIONは必須)
		size_t elementSize = 0;        // 1頂点分のバイト数
		size_t count = 0;              // 頂点数
		std::vector<uint8_t> bytes;    // count * elementSize (隙間なく詰めた状態)
	};

	// 元のプリミティブのインデックス
	struct PrimitiveSource
	{
		bool valid = true;             // 読めなかった (インデックスが壊れているなど) らfalse。そのプリミティブは削除する
		bool triangles = true;         // 三角形 (TRIANGLES/STRIP/FAN) ならtrue。点・線ならfalse
		bool hasIndices = true;        // 点・線でインデックスがなければfalse
		std::vector<uint32_t> indices; // 三角形なら三角形リストにしたもの、点・線なら元のインデックス (元accessor上の頂点番号)
	};

	// 頂点コピーに使う元データ
	struct SeparateSource
	{
		std::map<std::string, VertexAttribute> attributes;                       // accessor ID → 内容
		std::map<std::pair<std::string, size_t>, PrimitiveSource> primitives;    // (メッシュID, プリミティブ番号) → インデックス
	};

	template<typename T>
	std::vector<uint8_t> ReadAccessorBytes(const Document& document, const GLTFResourceReader& reader, const Accessor& accessor)
	{
		const std::vector<T> values = reader.ReadBinaryData<T>(document, accessor);
		std::vector<uint8_t> bytes(values.size() * sizeof(T));
		if (!bytes.empty())
		{
			std::memcpy(bytes.data(), values.data(), bytes.size());
		}
		return bytes;
	}

	// sparseやインターリーブはSDKが展開するので、結果は常に隙間なく詰めた配列になる
	VertexAttribute ReadVertexAttribute(const Document& document, const GLTFResourceReader& reader, const std::string& accessorId)
	{
		const Accessor& accessor = document.accessors.Get(accessorId);

		VertexAttribute attr;
		attr.type = accessor.type;
		attr.componentType = accessor.componentType;
		attr.normalized = accessor.normalized;
		attr.hasMinMax = !accessor.min.empty() && !accessor.max.empty();
		attr.elementSize = Accessor::GetComponentTypeSize(accessor.componentType) * Accessor::GetTypeCount(accessor.type);
		attr.count = accessor.count;

		switch (accessor.componentType)
		{
		case COMPONENT_BYTE:           attr.bytes = ReadAccessorBytes<int8_t>(document, reader, accessor); break;
		case COMPONENT_UNSIGNED_BYTE:  attr.bytes = ReadAccessorBytes<uint8_t>(document, reader, accessor); break;
		case COMPONENT_SHORT:          attr.bytes = ReadAccessorBytes<int16_t>(document, reader, accessor); break;
		case COMPONENT_UNSIGNED_SHORT: attr.bytes = ReadAccessorBytes<uint16_t>(document, reader, accessor); break;
		case COMPONENT_UNSIGNED_INT:   attr.bytes = ReadAccessorBytes<uint32_t>(document, reader, accessor); break;
		case COMPONENT_FLOAT:          attr.bytes = ReadAccessorBytes<float>(document, reader, accessor); break;
		default:
			throw std::runtime_error("unsupported component type in accessor " + accessorId);
		}

		if (attr.elementSize == 0 || attr.bytes.size() != attr.count * attr.elementSize)
		{
			throw std::runtime_error("unexpected data size in accessor " + accessorId);
		}
		return attr;
	}

	// 成分1つを数値として読む (min/maxの計算用。正規化型も元の整数値のまま扱う)
	double ReadComponent(const uint8_t* p, ComponentType componentType)
	{
		switch (componentType)
		{
		case COMPONENT_BYTE:           { int8_t v;   std::memcpy(&v, p, sizeof(v)); return v; }
		case COMPONENT_UNSIGNED_BYTE:  { uint8_t v;  std::memcpy(&v, p, sizeof(v)); return v; }
		case COMPONENT_SHORT:          { int16_t v;  std::memcpy(&v, p, sizeof(v)); return v; }
		case COMPONENT_UNSIGNED_SHORT: { uint16_t v; std::memcpy(&v, p, sizeof(v)); return v; }
		case COMPONENT_UNSIGNED_INT:   { uint32_t v; std::memcpy(&v, p, sizeof(v)); return v; }
		case COMPONENT_FLOAT:          { float v;    std::memcpy(&v, p, sizeof(v)); return v; }
		default:                       return 0.0;
		}
	}

	// 指定した頂点 (元accessor上の番号) だけを並べたbufferView+accessorを追加し、accessorのIDを返す。
	// 頂点属性の各要素は4バイト境界に揃える必要があるので、要素サイズが4の倍数でなければbyteStrideを付ける。
	// min/maxは元accessorにあったとき、またはforceMinMax (POSITIONは必須) のときに計算する
	std::string AddGatheredAccessor(Document& document, BinaryBuilder& bin, const VertexAttribute& attr, const std::vector<uint32_t>& vertices,
		bool forceMinMax = false)
	{
		const size_t stride = (attr.elementSize + 3U) & ~size_t(3U);
		std::vector<uint8_t> data(vertices.size() * stride, 0);
		for (size_t k = 0; k < vertices.size(); ++k)
		{
			if (vertices[k] >= attr.count)
			{
				throw std::runtime_error("vertex index out of range");
			}
			std::memcpy(&data[k * stride], &attr.bytes[vertices[k] * attr.elementSize], attr.elementSize);
		}

		BufferView view = bin.Append(data.data(), data.size());
		view.target = BufferViewTarget::ARRAY_BUFFER;
		if (stride != attr.elementSize)
		{
			view.byteStride = stride;
		}
		const std::string viewId = document.bufferViews.Append(std::move(view), AppendIdPolicy::GenerateOnEmpty).id;

		Accessor accessor;
		accessor.bufferViewId = viewId;
		accessor.byteOffset = 0;
		accessor.componentType = attr.componentType;
		accessor.normalized = attr.normalized;
		accessor.count = vertices.size();
		accessor.type = attr.type;

		if ((attr.hasMinMax || forceMinMax) && !vertices.empty())
		{
			const size_t components = Accessor::GetTypeCount(attr.type);
			const size_t componentSize = Accessor::GetComponentTypeSize(attr.componentType);
			std::vector<double> mn(components, DBL_MAX), mx(components, -DBL_MAX);
			for (uint32_t v : vertices)
			{
				const uint8_t* p = &attr.bytes[v * attr.elementSize];
				for (size_t c = 0; c < components; ++c)
				{
					const double value = ReadComponent(p + c * componentSize, attr.componentType);
					mn[c] = (std::min)(mn[c], value);
					mx[c] = (std::max)(mx[c], value);
				}
			}
			for (size_t c = 0; c < components; ++c)
			{
				accessor.min.push_back(static_cast<float>(mn[c]));
				accessor.max.push_back(static_cast<float>(mx[c]));
			}
		}

		return document.accessors.Append(std::move(accessor), AppendIdPolicy::GenerateOnEmpty).id;
	}

	// accessorやbufferViewを番号で参照しないことが分かっている拡張。
	// これ以外の拡張があると、使われなくなったデータを削除したときに番号がずれて壊れるおそれがあるので削除しない
	bool IsExtensionSafeForCompaction(const std::string& name)
	{
		static const char* const safe[] = {
			"MSFT_lod", "MSFT_texture_dds", "KHR_texture_transform", "KHR_lights_punctual", "KHR_mesh_quantization",
			"KHR_texture_basisu", "KHR_materials_variants", "EXT_texture_webp", "EXT_texture_avif",
		};
		for (const char* s : safe)
		{
			if (name == s)
			{
				return true;
			}
		}
		return name.compare(0, 14, "KHR_materials_") == 0;
	}

	// IndexedContainerから、keepに含まれる要素だけを順番を保って残す (Removeは1回ごとに全要素を数え直すので使わない)
	template<typename T>
	size_t KeepElements(IndexedContainer<const T>& container, const std::set<std::string>& keep)
	{
		std::vector<T> kept;
		kept.reserve(container.Size());
		for (const auto& element : container.Elements())
		{
			if (keep.count(element.id))
			{
				kept.push_back(element);
			}
		}
		const size_t removed = container.Size() - kept.size();
		if (removed > 0)
		{
			container.Clear();
			for (auto& element : kept)
			{
				container.Append(std::move(element), AppendIdPolicy::ThrowOnEmpty);
			}
		}
		return removed;
	}

	// どこからも使われなくなったaccessorとbufferViewを削除し、バイナリを詰め直す (--draco-ready)
	void RemoveUnusedData(Document& document, BinaryBuilder& bin)
	{
		for (const auto& name : document.extensionsUsed)
		{
			if (!IsExtensionSafeForCompaction(name))
			{
				std::cerr << "Warning: unused accessors and buffer views are kept because the extension " << name
					<< " may refer to them by index\n";
				return;
			}
		}

		std::set<std::string> usedAccessors;
		for (const auto& mesh : document.meshes.Elements())
		{
			for (const auto& primitive : mesh.primitives)
			{
				for (const auto& attribute : primitive.attributes)
				{
					usedAccessors.insert(attribute.second);
				}
				for (const auto& target : primitive.targets)
				{
					usedAccessors.insert(target.positionsAccessorId);
					usedAccessors.insert(target.normalsAccessorId);
					usedAccessors.insert(target.tangentsAccessorId);
				}
				usedAccessors.insert(primitive.indicesAccessorId);
			}
		}
		for (const auto& skin : document.skins.Elements())
		{
			usedAccessors.insert(skin.inverseBindMatricesAccessorId);
		}
		for (const auto& animation : document.animations.Elements())
		{
			for (const auto& sampler : animation.samplers.Elements())
			{
				usedAccessors.insert(sampler.inputAccessorId);
				usedAccessors.insert(sampler.outputAccessorId);
			}
		}
		usedAccessors.erase(std::string());

		std::set<std::string> usedBufferViews;
		for (const auto& accessor : document.accessors.Elements())
		{
			if (usedAccessors.count(accessor.id))
			{
				usedBufferViews.insert(accessor.bufferViewId);
				if (accessor.sparse.count > 0)
				{
					usedBufferViews.insert(accessor.sparse.indicesBufferViewId);
					usedBufferViews.insert(accessor.sparse.valuesBufferViewId);
				}
			}
		}
		for (const auto& image : document.images.Elements())
		{
			usedBufferViews.insert(image.bufferViewId);
		}
		usedBufferViews.erase(std::string());

		const size_t removedAccessors = KeepElements(document.accessors, usedAccessors);
		const size_t removedViews = KeepElements(document.bufferViews, usedBufferViews);

		// 残ったbufferViewだけでバイナリを作り直す
		BinaryBuilder packed;
		packed.bufferId = bin.bufferId;
		std::vector<BufferView> views;
		for (const auto& view : document.bufferViews.Elements())
		{
			BufferView placed = packed.Append(bin.blob.data() + view.byteOffset, view.byteLength);
			BufferView newView = view;
			newView.byteOffset = placed.byteOffset;
			views.push_back(std::move(newView));
		}
		for (auto& view : views)
		{
			document.bufferViews.Replace(std::move(view));
		}
		const size_t before = bin.blob.size();
		bin = std::move(packed);

		std::cout << "Removed unused data: accessors=" << removedAccessors << " bufferViews=" << removedViews
			<< " (binary " << before << " -> " << bin.blob.size() << " bytes)\n";
	}

	//--------------------------------------------------------------------------
	// LOD生成 (meshoptimizer)
	//--------------------------------------------------------------------------
	enum class PrimitiveAction
	{
		Keep,     // 元のプリミティブをそのまま使う (三角形以外など)
		Replace,  // 簡略化したインデックスに差し替える
		Drop,     // 簡略化で消滅したので含めない
	};

	struct PrimitiveLod
	{
		PrimitiveAction action = PrimitiveAction::Keep;
		std::vector<uint32_t> indices;
		size_t vertexCount = 0;
	};

	// levels[LOD番号-1][プリミティブ番号]
	struct MeshLod
	{
		std::vector<std::vector<PrimitiveLod>> levels;
	};

	// 簡略化の入力。複数のプリミティブが巨大な頂点accessorを共有している場合に備え、
	// プリミティブが参照する頂点だけを詰めたローカル配列で簡略化する。
	struct SourcePrimitive
	{
		bool simplifiable = false;
		std::vector<float> positions;          // ローカル頂点の位置
		std::vector<uint32_t> indices;         // ローカル頂点へのインデックス
		std::vector<uint32_t> localToGlobal;   // ローカル頂点番号 → accessor上の頂点番号
		size_t vertexCount = 0;                // ローカル頂点数
		size_t globalVertexCount = 0;          // accessor上の頂点数 (インデックス型の決定用)
	};

	// 頂点位置の読み込み結果をaccessor単位でキャッシュする
	class PositionCache
	{
	public:
		const std::vector<float>& Get(const Document& document, const GLTFResourceReader& reader, const std::string& accessorId)
		{
			auto it = m_cache.find(accessorId);
			if (it == m_cache.end())
			{
				const Accessor& accessor = document.accessors.Get(accessorId);
				it = m_cache.emplace(accessorId, MeshPrimitiveUtils::GetPositions(document, reader, accessor)).first;
			}
			return it->second;
		}

		// グローバル→ローカル変換用の作業領域 (未使用はUINT32_MAX)
		std::vector<uint32_t>& Remap(size_t size)
		{
			if (m_remap.size() < size)
			{
				m_remap.resize(size, UINT32_MAX);
			}
			return m_remap;
		}

	private:
		std::map<std::string, std::vector<float>> m_cache;
		std::vector<uint32_t> m_remap;
	};

	SourcePrimitive ReadSourcePrimitive(const Document& document, const GLTFResourceReader& reader, const MeshPrimitive& primitive, PositionCache& cache)
	{
		SourcePrimitive src;
		if (primitive.mode != MESH_TRIANGLES || !primitive.HasAttribute(ACCESSOR_POSITION))
		{
			return src;
		}

		try
		{
			const std::vector<float>& global = cache.Get(document, reader, primitive.GetAttributeAccessorId(ACCESSOR_POSITION));
			src.globalVertexCount = global.size() / 3;

			std::vector<uint32_t> globalIndices;
			if (primitive.indicesAccessorId.empty())
			{
				globalIndices.resize(src.globalVertexCount);
				std::iota(globalIndices.begin(), globalIndices.end(), 0U);
			}
			else
			{
				globalIndices = MeshPrimitiveUtils::GetIndices32(document, reader, primitive);
			}

			// 参照されている頂点だけをローカル配列に詰める
			std::vector<uint32_t>& remap = cache.Remap(src.globalVertexCount);
			src.indices.reserve(globalIndices.size());
			for (uint32_t g : globalIndices)
			{
				if (g >= src.globalVertexCount)
				{
					throw std::runtime_error("index out of range");
				}
				if (remap[g] == UINT32_MAX)
				{
					remap[g] = static_cast<uint32_t>(src.localToGlobal.size());
					src.localToGlobal.push_back(g);
					src.positions.insert(src.positions.end(), &global[g * 3], &global[g * 3] + 3);
				}
				src.indices.push_back(remap[g]);
			}
			for (uint32_t g : src.localToGlobal)
			{
				remap[g] = UINT32_MAX; // 作業領域を元に戻す
			}
			src.vertexCount = src.localToGlobal.size();

			src.simplifiable = src.vertexCount > 0 && src.indices.size() >= 3 && (src.indices.size() % 3) == 0;
		}
		catch (const std::exception& ex)
		{
			std::cerr << "Warning: skip primitive (" << ex.what() << ")\n";
			src = SourcePrimitive();
		}
		return src;
	}

	MeshLod GenerateMeshLod(const Document& document, const GLTFResourceReader& reader, const Mesh& mesh, const LodSettings& settings, PositionCache& cache)
	{
		MeshLod result;

		std::vector<SourcePrimitive> sources;
		sources.reserve(mesh.primitives.size());
		size_t baseTotal = 0;
		for (const auto& primitive : mesh.primitives)
		{
			sources.push_back(ReadSourcePrimitive(document, reader, primitive, cache));
			if (sources.back().simplifiable)
			{
				baseTotal += sources.back().indices.size();
			}
		}
		if (baseTotal == 0)
		{
			return result;
		}

		const unsigned int options = settings.lockBorder ? meshopt_SimplifyLockBorder : 0;

		// 前のLODの結果を入力にして段階的に簡略化する
		std::vector<std::vector<uint32_t>> current(sources.size());
		for (size_t i = 0; i < sources.size(); ++i)
		{
			current[i] = sources[i].indices;
		}
		size_t prevTotal = baseTotal;

		for (const auto& level : settings.levels)
		{
			std::vector<PrimitiveLod> prims(sources.size());
			size_t total = 0;
			bool anyAlive = false;

			for (size_t i = 0; i < sources.size(); ++i)
			{
				const SourcePrimitive& src = sources[i];
				PrimitiveLod& out = prims[i];

				if (!src.simplifiable)
				{
					out.action = PrimitiveAction::Keep;
					anyAlive = true;
					continue;
				}

				const std::vector<uint32_t>& in = current[i];
				if (in.empty())
				{
					out.action = PrimitiveAction::Drop;
					continue;
				}

				const size_t target = static_cast<size_t>(src.indices.size() / 3 * level.ratio) * 3;
				std::vector<uint32_t> dst(in.size());
				size_t count = in.size();

				if (target < in.size())
				{
					float resultError = 0.0f;
					count = meshopt_simplify(dst.data(), in.data(), in.size(),
						src.positions.data(), src.vertexCount, sizeof(float) * 3,
						target, level.maxError, options, &resultError);
				}
				else
				{
					dst = in;
				}
				dst.resize(count);

				if (count == 0)
				{
					out.action = PrimitiveAction::Drop;
					current[i].clear();
					continue;
				}

				meshopt_optimizeVertexCache(dst.data(), dst.data(), dst.size(), src.vertexCount);

				// 出力はaccessor上の頂点番号に戻す
				out.action = PrimitiveAction::Replace;
				out.indices.resize(dst.size());
				for (size_t k = 0; k < dst.size(); ++k)
				{
					out.indices[k] = src.localToGlobal[dst[k]];
				}
				out.vertexCount = src.globalVertexCount;
				current[i] = std::move(dst);
				total += count;
				anyAlive = true;
			}

			// ほとんど減らなかった / 全部消えた場合はこのLOD以降を作らない
			if (!anyAlive || total == 0 || total > prevTotal * settings.minReduction)
			{
				break;
			}

			result.levels.push_back(std::move(prims));
			prevTotal = total;
		}

		return result;
	}

	// 全メッシュの頂点データとインデックスを読む (--draco-ready)。詰め直しより先に呼ぶこと
	SeparateSource ReadSeparateSource(const Document& document, const GLTFResourceReader& reader)
	{
		SeparateSource source;
		auto readAttribute = [&](const std::string& accessorId)
		{
			if (!accessorId.empty() && !source.attributes.count(accessorId))
			{
				source.attributes.emplace(accessorId, ReadVertexAttribute(document, reader, accessorId));
			}
		};

		for (const auto& mesh : document.meshes.Elements())
		{
			for (size_t i = 0; i < mesh.primitives.size(); ++i)
			{
				const MeshPrimitive& primitive = mesh.primitives[i];
				if (primitive.extensions.count("KHR_draco_mesh_compression") ||
					document.extensionsUsed.count("KHR_draco_mesh_compression"))
				{
					throw std::runtime_error("the input is already Draco-compressed (mesh " + mesh.id + ")");
				}
				for (const auto& attribute : primitive.attributes)
				{
					readAttribute(attribute.second);
				}
				for (const auto& target : primitive.targets)
				{
					readAttribute(target.positionsAccessorId);
					readAttribute(target.normalsAccessorId);
					readAttribute(target.tangentsAccessorId);
				}

				PrimitiveSource ps;
				ps.triangles = primitive.mode == MESH_TRIANGLES || primitive.mode == MESH_TRIANGLE_STRIP || primitive.mode == MESH_TRIANGLE_FAN;
				try
				{
					if (ps.triangles)
					{
						// strip/fanは三角形リストに、インデックスがなければ0,1,2,...にする
						ps.indices = MeshPrimitiveUtils::GetTriangulatedIndices32(document, reader, primitive);
					}
					else if (!primitive.indicesAccessorId.empty())
					{
						ps.indices = MeshPrimitiveUtils::GetIndices32(document, reader, primitive);
					}
					else
					{
						ps.hasIndices = false;
					}
				}
				catch (const std::exception& ex)
				{
					std::cerr << "Warning: mesh " << mesh.id << " primitive " << i << " is removed (" << ex.what() << ")\n";
					ps.valid = false;
					ps.indices.clear();
				}
				source.primitives.emplace(std::make_pair(mesh.id, i), std::move(ps));
			}
		}
		return source;
	}

	// --draco-ready の処理結果
	struct DracoReadyStats
	{
		size_t degenerateTriangles = 0;   // 縮退していたので除いた三角形
		size_t invalidTriangles = 0;      // 範囲外のインデックスを持つので除いた三角形
		size_t removedPrimitives = 0;     // 三角形が残らなかったので削除したプリミティブ
		size_t removedMeshes = 0;         // プリミティブが残らなかったので削除したメッシュ
		size_t pointLinePrimitives = 0;   // 点・線のプリミティブ (glTF-Toolkitでは正しく圧縮できない)
	};

	// プリミティブの頂点属性を、使う頂点だけのaccessorに置き換える。
	// globalIndices : 元accessor上の頂点番号によるインデックス (インデックスなしのプリミティブは空)
	void SeparatePrimitiveVertices(Document& document, BinaryBuilder& bin, const SeparateSource& source, MeshPrimitive& primitive,
		const std::vector<uint32_t>& globalIndices, bool hasIndices)
	{
		if (primitive.attributes.empty())
		{
			return;
		}
		const VertexAttribute& first = source.attributes.at(primitive.attributes.begin()->second);

		// 使う頂点を初出順に並べる (インデックスなしなら全頂点をそのまま)
		std::vector<uint32_t> vertices;
		std::vector<uint32_t> localIndices;
		if (hasIndices)
		{
			std::unordered_map<uint32_t, uint32_t> remap;
			remap.reserve(globalIndices.size());
			localIndices.reserve(globalIndices.size());
			for (uint32_t g : globalIndices)
			{
				auto [it, inserted] = remap.emplace(g, static_cast<uint32_t>(vertices.size()));
				if (inserted)
				{
					vertices.push_back(g);
				}
				localIndices.push_back(it->second);
			}
		}
		else
		{
			vertices.resize(first.count);
			std::iota(vertices.begin(), vertices.end(), 0U);
		}

		for (auto& attribute : primitive.attributes)
		{
			attribute.second = AddGatheredAccessor(document, bin, source.attributes.at(attribute.second), vertices,
				attribute.first == ACCESSOR_POSITION);
		}
		for (auto& target : primitive.targets)
		{
			for (std::string* id : { &target.positionsAccessorId, &target.normalsAccessorId, &target.tangentsAccessorId })
			{
				if (!id->empty())
				{
					*id = AddGatheredAccessor(document, bin, source.attributes.at(*id), vertices, id == &target.positionsAccessorId);
				}
			}
		}
		if (hasIndices)
		{
			primitive.indicesAccessorId = AddIndexAccessor(document, bin, localIndices, vertices.size());
		}
		else
		{
			primitive.indicesAccessorId.clear();
		}
	}

	// プリミティブをglTF-ToolkitでDraco圧縮できる形にする (--draco-ready)。
	// indices : 三角形なら三角形リストのインデックス、点・線なら元のインデックス (どちらも元accessor上の頂点番号)
	// 三角形は範囲外のインデックスを持つものと縮退したものを除く。縮退の判定はDracoと同じく、2つの角の位置がビット単位で同じもの
	// (Dracoは同じ値の位置をまとめてから、同じ位置を2回使う面を除いて符号化する)。
	// 戻り値 : 何か残ればtrue。三角形が残らなければfalse (プリミティブを削除する)
	bool MakeDracoReadyPrimitive(Document& document, BinaryBuilder& bin, const SeparateSource& source, MeshPrimitive& primitive,
		bool triangles, const std::vector<uint32_t>& indices, bool hasIndices, DracoReadyStats& stats)
	{
		if (!triangles)
		{
			++stats.pointLinePrimitives;
			SeparatePrimitiveVertices(document, bin, source, primitive, indices, hasIndices);
			return true;
		}

		std::string positionId;
		if (!primitive.TryGetAttributeAccessorId(ACCESSOR_POSITION, positionId))
		{
			++stats.removedPrimitives;   // 位置のない三角形は描けない
			return false;
		}
		const VertexAttribute& position = source.attributes.at(positionId);
		const size_t size = position.elementSize;

		std::vector<uint32_t> kept;
		kept.reserve(indices.size());
		for (size_t t = 0; t + 2 < indices.size(); t += 3)
		{
			const uint32_t a = indices[t], b = indices[t + 1], c = indices[t + 2];
			if (a >= position.count || b >= position.count || c >= position.count)
			{
				++stats.invalidTriangles;
				continue;
			}
			const uint8_t* pa = &position.bytes[a * size];
			const uint8_t* pb = &position.bytes[b * size];
			const uint8_t* pc = &position.bytes[c * size];
			if (std::memcmp(pa, pb, size) == 0 || std::memcmp(pb, pc, size) == 0 || std::memcmp(pa, pc, size) == 0)
			{
				++stats.degenerateTriangles;
				continue;
			}
			kept.insert(kept.end(), { a, b, c });
		}
		if (kept.empty())
		{
			++stats.removedPrimitives;
			return false;
		}

		primitive.mode = MESH_TRIANGLES;
		SeparatePrimitiveVertices(document, bin, source, primitive, kept, true);
		return true;
	}

	// 元のメッシュをDraco圧縮できる形にする (--draco-ready)。meshIds は入力にあったメッシュ (LODメッシュは含めない)。
	// プリミティブが残らなかったメッシュは削除し、それを使っていたノードからメッシュ (とスキン・モーフの重み) を外す
	void MakeMeshesDracoReady(Document& document, BinaryBuilder& bin, const SeparateSource& source, const std::vector<std::string>& meshIds,
		DracoReadyStats& stats)
	{
		std::set<std::string> emptyMeshes;
		for (const auto& meshId : meshIds)
		{
			Mesh mesh = document.meshes.Get(meshId);
			std::vector<MeshPrimitive> primitives;
			for (size_t i = 0; i < mesh.primitives.size(); ++i)
			{
				const PrimitiveSource& ps = source.primitives.at(std::make_pair(meshId, i));
				if (!ps.valid)
				{
					++stats.removedPrimitives;
					continue;
				}
				MeshPrimitive primitive = mesh.primitives[i];
				if (MakeDracoReadyPrimitive(document, bin, source, primitive, ps.triangles, ps.indices, ps.hasIndices, stats))
				{
					primitives.push_back(std::move(primitive));
				}
			}

			if (primitives.empty())
			{
				emptyMeshes.insert(meshId);
				continue;
			}
			mesh.primitives = std::move(primitives);
			document.meshes.Replace(std::move(mesh));
		}

		if (emptyMeshes.empty())
		{
			return;
		}
		for (const auto& node : document.nodes.Elements())
		{
			if (emptyMeshes.count(node.meshId))
			{
				Node changed = node;
				std::cerr << "Warning: node " << node.id << (node.name.empty() ? "" : " (" + node.name + ")")
					<< " no longer has a mesh (all its triangles were degenerate)\n";
				changed.meshId.clear();
				changed.skinId.clear();     // skin と weights は mesh がないと持てない
				changed.weights.clear();
				document.nodes.Replace(std::move(changed));
			}
		}
		std::set<std::string> keep;
		for (const auto& mesh : document.meshes.Elements())
		{
			if (!emptyMeshes.count(mesh.id))
			{
				keep.insert(mesh.id);
			}
		}
		stats.removedMeshes += KeepElements(document.meshes, keep);
	}

	// extrasのJSONにMSFT_screencoverageを設定する (既存のextrasは保持)
	std::string SetScreenCoverage(const std::string& extras, const std::vector<double>& coverages)
	{
		namespace rj = Microsoft::glTF::rapidjson;

		rj::Document d;
		if (!extras.empty())
		{
			d.Parse(extras.c_str());
		}
		if (extras.empty() || d.HasParseError() || !d.IsObject())
		{
			if (!extras.empty())
			{
				std::cerr << "Warning: node extras is not a JSON object and will be replaced\n";
			}
			d.SetObject();
		}

		auto& a = d.GetAllocator();
		d.RemoveMember("MSFT_screencoverage");

		rj::Value arr(rj::kArrayType);
		for (double c : coverages)
		{
			arr.PushBack(c, a);
		}
		d.AddMember("MSFT_screencoverage", arr, a);

		return Microsoft::glTF::Serialize(static_cast<const rj::Value&>(d));
	}

	// LODを付ける対象のノード: メッシュを持ち、既存のMSFT_lod(本体・LODノードとも)に関わらないもの
	std::set<std::string> CollectTargetNodes(const Document& document)
	{
		std::set<std::string> excluded;
		for (const auto& node : document.nodes.Elements())
		{
			auto it = node.extensions.find("MSFT_lod");
			if (it == node.extensions.end())
			{
				continue;
			}
			excluded.insert(node.id);
			auto d = RapidJsonUtils::CreateDocumentFromString(it->second);
			if (d.IsObject() && d.HasMember("ids") && d["ids"].IsArray())
			{
				for (const auto& v : d["ids"].GetArray())
				{
					if (v.IsUint() && v.GetUint() < document.nodes.Size())
					{
						excluded.insert(document.nodes[v.GetUint()].id);
					}
				}
			}
		}

		std::set<std::string> targets;
		for (const auto& node : document.nodes.Elements())
		{
			if (!node.meshId.empty() && !excluded.count(node.id))
			{
				targets.insert(node.id);
			}
		}
		return targets;
	}

	// メッシュ毎にLODメッシュを追加する (同じメッシュを使うノード間で共有)。
	// separateがnullなら頂点データは元メッシュと共有し、インデックスだけを追加する。
	// separateがあれば (--draco-ready) 各プリミティブをDraco圧縮できる形にする (statsに結果を足す)。
	// 戻り値: 元メッシュID → LOD1, LOD2, ... のメッシュID
	std::map<std::string, std::vector<std::string>> AddLodMeshes(Document& document, const std::map<std::string, MeshLod>& meshLods, BinaryBuilder& bin,
		const SeparateSource* separate, DracoReadyStats* stats)
	{
		std::map<std::string, std::vector<std::string>> lodMeshIds;
		for (const auto& [meshId, lod] : meshLods)
		{
			// meshesへのAppendで参照が無効になるのでコピーしておく
			const Mesh mesh = document.meshes.Get(meshId);
			std::vector<std::string>& ids = lodMeshIds[meshId];

			for (size_t level = 0; level < lod.levels.size(); ++level)
			{
				Mesh lodMesh = mesh;
				lodMesh.id.clear();
				lodMesh.name = mesh.name + "_LOD" + std::to_string(level + 1);
				lodMesh.primitives.clear();

				const auto& prims = lod.levels[level];
				for (size_t i = 0; i < prims.size(); ++i)
				{
					const PrimitiveLod& p = prims[i];
					if (p.action == PrimitiveAction::Drop)
					{
						continue;
					}

					MeshPrimitive primitive = mesh.primitives[i];
					if (separate)
					{
						// Draco圧縮できる形にして、頂点データも含めてこのプリミティブ専用のaccessorにする
						bool kept = false;
						if (p.action == PrimitiveAction::Replace)
						{
							kept = MakeDracoReadyPrimitive(document, bin, *separate, primitive, true, p.indices, true, *stats);
						}
						else
						{
							const PrimitiveSource& ps = separate->primitives.at(std::make_pair(meshId, i));
							kept = ps.valid && MakeDracoReadyPrimitive(document, bin, *separate, primitive, ps.triangles, ps.indices, ps.hasIndices, *stats);
						}
						if (!kept)
						{
							continue;
						}
					}
					else if (p.action == PrimitiveAction::Replace)
					{
						primitive.indicesAccessorId = AddIndexAccessor(document, bin, p.indices, p.vertexCount);
						primitive.mode = MESH_TRIANGLES;
					}
					lodMesh.primitives.push_back(std::move(primitive));
				}

				if (lodMesh.primitives.empty())
				{
					// 三角形が残らなかった (--draco-ready で縮退した三角形を除いた結果)。これ以降のLODも作らない
					break;
				}
				ids.push_back(document.meshes.Append(std::move(lodMesh), AppendIdPolicy::GenerateOnEmpty).id);
			}
		}
		return lodMeshIds;
	}

	size_t CountLodMeshes(const std::map<std::string, std::vector<std::string>>& lodMeshIds)
	{
		size_t c = 0;
		for (const auto& m : lodMeshIds)
		{
			c += m.second.size();
		}
		return c;
	}

	// LODメッシュとLODノードを追加し、各ノードにMSFT_lodを設定する
	void AddLods(Document& document, const std::map<std::string, MeshLod>& meshLods, BinaryBuilder& bin, const LodSettings& settings,
		const SeparateSource* separate, DracoReadyStats* stats)
	{
		const auto lodMeshIds = AddLodMeshes(document, meshLods, bin, separate, stats);

		// ノード毎にLODノードを作ってMSFT_lodを設定する
		const std::set<std::string> targetNodes = CollectTargetNodes(document);
		const size_t originalNodeCount = document.nodes.Size();
		size_t lodNodeCount = 0;
		for (size_t n = 0; n < originalNodeCount; ++n)
		{
			Node node = document.nodes[n];
			if (!targetNodes.count(node.id))
			{
				continue;
			}
			auto it = lodMeshIds.find(node.meshId);
			if (it == lodMeshIds.end() || it->second.empty())
			{
				continue;
			}

			std::ostringstream lodIds;
			lodIds << "{\"ids\":[";
			for (size_t level = 0; level < it->second.size(); ++level)
			{
				// LODノードは元ノードと同じ変換を持ち、メッシュだけ差し替える。
				// 子ノードは元ノードの子をそのまま使う想定なので持たせない。
				Node lodNode;
				lodNode.name = node.name + "_LOD" + std::to_string(level + 1);
				lodNode.meshId = it->second[level];
				lodNode.skinId = node.skinId;
				lodNode.weights = node.weights;
				lodNode.matrix = node.matrix;
				lodNode.translation = node.translation;
				lodNode.rotation = node.rotation;
				lodNode.scale = node.scale;

				const std::string lodNodeId = document.nodes.Append(std::move(lodNode), AppendIdPolicy::GenerateOnEmpty).id;
				if (level > 0) lodIds << ",";
				lodIds << document.nodes.GetIndex(lodNodeId);
				++lodNodeCount;
			}
			lodIds << "]}";

			// MSFT_screencoverage[i] = LOD i を使う画面占有率の下限 (要素数 = LOD数 = ids + 1)
			std::vector<double> coverages;
			for (size_t level = 0; level < it->second.size(); ++level)
			{
				coverages.push_back(settings.levels[level].coverage);
			}
			coverages.push_back(settings.cullCoverage); // 最後のLODの下限

			node.extensions["MSFT_lod"] = lodIds.str();
			node.extras = SetScreenCoverage(node.extras, coverages);
			document.nodes.Replace(std::move(node));
		}

		if (lodNodeCount > 0)
		{
			document.extensionsUsed.insert("MSFT_lod");
		}

		std::cout << "Added: LOD meshes=" << CountLodMeshes(lodMeshIds)
			<< " LOD nodes=" << lodNodeCount << "\n";
	}

	// 確認用: LODメッシュを追加し、各ノードのメッシュを指定レベルのLODメッシュに差し替える。
	// 元のメッシュはどこからも参照されなくなるが、ドキュメントには残す。
	// 削減が止まって指定レベルまで作られなかったメッシュは、作られた最後のLOD(無ければ元のメッシュ)を使う。
	void ApplyPreviewLod(Document& document, const std::map<std::string, MeshLod>& meshLods, BinaryBuilder& bin, const LodSettings& settings,
		const SeparateSource* separate, DracoReadyStats* stats)
	{
		const auto lodMeshIds = AddLodMeshes(document, meshLods, bin, separate, stats);

		size_t replaced = 0;
		size_t fallback = 0;
		for (const auto& nodeId : CollectTargetNodes(document))
		{
			Node node = document.nodes.Get(nodeId);
			auto it = lodMeshIds.find(node.meshId);
			if (it == lodMeshIds.end() || it->second.empty())
			{
				++fallback;
				continue;
			}

			const size_t level = (std::min)(settings.previewLevel, it->second.size());
			if (level < settings.previewLevel)
			{
				++fallback;
			}
			node.meshId = it->second[level - 1];
			document.nodes.Replace(std::move(node));
			++replaced;
		}

		std::cout << "Preview LOD" << settings.previewLevel << ": LOD meshes=" << CountLodMeshes(lodMeshIds)
			<< " replaced nodes=" << replaced
			<< " (nodes using a higher-detail mesh because LOD" << settings.previewLevel << " was not generated: " << fallback << ")\n";
	}

	//--------------------------------------------------------------------------
	// 書き出し
	//--------------------------------------------------------------------------

	// 外部ファイル参照の画像を出力先フォルダへコピー (同じフォルダなら何もしない)
	void CopyExternalImages(const Document& document, const fs::path& inDir, const fs::path& outDir)
	{
		std::error_code ec;
		if (fs::equivalent(inDir, outDir, ec))
		{
			return;
		}

		for (const auto& image : document.images.Elements())
		{
			if (image.uri.empty() || image.uri.compare(0, 5, "data:") == 0)
			{
				continue;
			}

			fs::path src = inDir / fs::u8path(image.uri);
			fs::path dst = outDir / fs::u8path(image.uri);
			fs::create_directories(dst.parent_path(), ec);
			if (!fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec))
			{
				std::cerr << "Warning: failed to copy image: " << image.uri << "\n";
			}
		}
	}

	void WriteDocument(Document& document, BinaryBuilder& bin, const fs::path& inPath, const fs::path& outPath)
	{
		const fs::path outDir = outPath.parent_path();
		const std::string outFileName = outPath.filename().u8string();
		auto streamWriter = std::make_shared<StreamWriter>(outDir);

		const bool glb = IsGlb(outPath);
		bin.blob.resize((bin.blob.size() + 3U) & ~size_t(3U), 0);

		Buffer buffer;
		buffer.id = bin.bufferId;
		buffer.byteLength = bin.blob.size();

		std::unique_ptr<GLBResourceWriter> glbWriter;

		if (glb)
		{
			// GLB: バイナリチャンクに書き込む (buffer.uriは空)
			glbWriter = std::make_unique<GLBResourceWriter>(streamWriter);
			BufferView whole;
			whole.bufferId = GLB_BUFFER_ID;
			whole.byteOffset = 0;
			whole.byteLength = bin.blob.size();
			if (!bin.blob.empty())
			{
				glbWriter->Write(whole, bin.blob.data());
			}
		}
		else
		{
			// glTF: 出力ファイル名に合わせた .bin を書き出す
			GLTFResourceWriter gltfWriter(streamWriter);
			buffer.uri = outPath.stem().u8string() + "." + BUFFER_EXTENSION;
			gltfWriter.WriteExternal(buffer.uri, bin.blob);
		}

		document.buffers.Clear();
		if (!bin.blob.empty())
		{
			document.buffers.Append(std::move(buffer), AppendIdPolicy::ThrowOnEmpty);
		}

		CopyExternalImages(document, inPath.parent_path(), outDir);

		const std::string manifest = Serialize(document, SerializeFlags::Pretty);

		if (glb)
		{
			glbWriter->Flush(manifest, outFileName);
		}
		else
		{
			auto stream = streamWriter->GetOutputStream(outFileName);
			stream->write(manifest.data(), manifest.size());
			if (!(*stream))
			{
				throw std::runtime_error("Failed to write: " + outFileName);
			}
		}
	}
}

int _tmain(int argc, _TCHAR* argv[])
{
	if (argc < 3)
	{
		if (argc == 2 && (std::wstring(argv[1]) == L"-h" || std::wstring(argv[1]) == L"--help"))
		{
			PrintUsage();
			return 0;
		}
		PrintUsage();
		return -1;
	}

	LodSettings settings;
	try
	{
		if (!ParseOptions(argc, argv, 3, settings))
		{
			PrintUsage();
			return 0;
		}
	}
	catch (const std::exception& ex)
	{
		std::cerr << "Error: " << ex.what() << "\n\n";
		PrintUsage();
		return -1;
	}

	errno_t err = 0;
	err = _tcsncpy_s(g_szInFile, _countof(g_szInFile), argv[1], _TRUNCATE);
	if (err != 0) return -1;

	err = _tcsncpy_s(g_szOutFile, _countof(g_szOutFile), argv[2], _TRUNCATE);
	if (err != 0) return -1;

	try
	{
		const fs::path inPath = fs::absolute(g_szInFile);
		const fs::path outPath = fs::absolute(g_szOutFile);

		if (fs::exists(outPath) && fs::equivalent(inPath, outPath))
		{
			std::wcerr << L"Error: input and output must be different files\n";
			return -1;
		}

		std::unique_ptr<GLTFResourceReader> reader;
		Document document = LoadDocument(inPath, reader);

		std::cout << "Loaded: meshes=" << document.meshes.Size()
			<< " nodes=" << document.nodes.Size()
			<< " accessors=" << document.accessors.Size()
			<< " bufferViews=" << document.bufferViews.Size()
			<< " buffers=" << document.buffers.Size() << "\n";

		PrintSettings(settings);

		// 確認用モードでは指定レベルより先のLODは不要
		if (settings.previewLevel > 0)
		{
			settings.levels.resize(settings.previewLevel);
		}

		// 1. LOD用インデックスを生成 (元バッファを読むので詰め直しより先に行う)
		//    対象ノードが使っているメッシュだけを処理する
		std::set<std::string> targetMeshes;
		for (const auto& nodeId : CollectTargetNodes(document))
		{
			targetMeshes.insert(document.nodes.Get(nodeId).meshId);
		}

		std::map<std::string, MeshLod> meshLods;
		if (!settings.noLod)
		{
			PositionCache positionCache;
			for (const auto& meshId : targetMeshes)
			{
				MeshLod lod = GenerateMeshLod(document, *reader, document.meshes.Get(meshId), settings, positionCache);
				if (!lod.levels.empty())
				{
					meshLods.emplace(meshId, std::move(lod));
				}
			}
		}

		// --draco-ready では全メッシュの頂点データとインデックスも詰め直し前に読んでおく
		std::unique_ptr<SeparateSource> separate;
		std::vector<std::string> originalMeshIds;
		DracoReadyStats dracoStats;
		if (settings.dracoReady)
		{
			separate = std::make_unique<SeparateSource>(ReadSeparateSource(document, *reader));
			for (const auto& mesh : document.meshes.Elements())
			{
				originalMeshIds.push_back(mesh.id);
			}
		}

		// 2. 既存データを1つのバッファに詰め直す
		BinaryBuilder bin;
		bin.bufferId = IsGlb(outPath) ? GLB_BUFFER_ID : "0";
		RepackBuffers(document, *reader, bin);

		// 3. LODメッシュ/ノードを追加してMSFT_lodを設定
		//    (確認用モードでは各ノードのメッシュを指定レベルのLODに差し替えるだけ)
		if (settings.noLod)
		{
			// LODは追加しない
		}
		else if (settings.previewLevel > 0)
		{
			ApplyPreviewLod(document, meshLods, bin, settings, separate.get(), &dracoStats);
		}
		else
		{
			AddLods(document, meshLods, bin, settings, separate.get(), &dracoStats);
		}

		// 4. 元のメッシュもDraco圧縮できる形にし、使われなくなったデータを取り除く (--draco-ready)
		if (settings.dracoReady)
		{
			MakeMeshesDracoReady(document, bin, *separate, originalMeshIds, dracoStats);
			RemoveUnusedData(document, bin);

			std::cout << "Draco-ready: removed degenerate triangles=" << dracoStats.degenerateTriangles
				<< " invalid triangles=" << dracoStats.invalidTriangles
				<< " primitives=" << dracoStats.removedPrimitives
				<< " meshes=" << dracoStats.removedMeshes << "\n";
			if (dracoStats.pointLinePrimitives > 0)
			{
				std::cerr << "Warning: " << dracoStats.pointLinePrimitives << " point/line primitives are kept;"
					" glTF-Toolkit cannot Draco-compress them correctly\n";
			}
		}

		// 5. 書き出し
		WriteDocument(document, bin, inPath, outPath);

		std::wcout << L"Saved: " << outPath.wstring() << L"\n";
	}
	catch (const std::exception& ex)
	{
		std::cerr << "Error: " << ex.what() << "\n";
		return -1;
	}

	return 0;
}
