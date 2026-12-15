#ifndef _Kompas3DPrint_StandardParts_hpp_
#define _Kompas3DPrint_StandardParts_hpp_

#include <CtrlLib/CtrlLib.h>
#include <algorithm>
#include <cmath>
#include "../Resources.h"
#include "../KompasAPI/Include/Kompas3D.h"

// Копия для предпросмотра: её перестроение не затрагивает компоненты из файла каталога.
struct StandardPartPreview {
	Doc3D doc;
	String path;

	static std::unique_ptr<StandardPartPreview> Open(const String& source) {
		auto model = std::make_unique<StandardPartPreview>();
		model->path = ForceExt(GetTempFileName("Kompas3DPrint-preview-"), ".m3d");
		if (!FileCopy(source, model->path)) {
			throw Kompas3DException("Не могу создать копию модели для предпросмотра: " + source.ToStd());
		}
		model->doc = Kompas3D::Open3D(model->path.ToStd(), false);
		if (!model->doc) throw Kompas3DException("Не могу открыть модель: " + source.ToStd());
		return model;
	}

	~StandardPartPreview() {
		try {
			if (doc) doc.Close();
		} catch (...) {
			RLOG("StandardParts: could not close preview document");
		}
		doc = Doc3D();
		if (!path.IsEmpty()) FileDelete(path);
	}
};

// Выбранное изделие: модель, исполнение и значения внешних переменных
struct StandardPartChoice {
	std::unique_ptr<StandardPartPreview> preview;
	String path;         // файл модели — из него вставляются компоненты
	String title;        // «DIN912 M3, L=10» — для кнопки на панели
	int embodiment = -1; // индекс исполнения КОМПАС
	VectorMap<String, double> params;
};

// Окно выбора изделия. Исполнение и параметры выбираются здесь, а не на панели процесса:
// элементы, добавленные на панель работающего процесса, КОМПАС не показывает без перезапуска
// процесса и не отдаёт их значения, а смена фантома у процесса его ломает
class StandardPartsSelector : public WithStandardPartsModelsLay<TopWindow>  {
private:
	std::unique_ptr<StandardPartPreview> preview;
	String docPath;
	Vector<String> paramVars; // переменная каждой строки параметров
	String lastPath;
	int lastEmbodiment = -1;
	Value lastEmbodimentLabel;
	VectorMap<String, double> lastParams;
	Index<int> folderNodes;
	Index<int> loadedTiles;
	TimeCallback galleryRefresh;
	TimeCallback modelRefresh;

	struct CatalogThumbnail {
		FileTime modified;
		int64 length = -1;
		Image image;
	};
	ArrayMap<String, CatalogThumbnail> thumbnails;

	static void DrawPreview(Draw& draw, const Rect& area, const Image& image) {
		const Size source = image.GetSize();
		if (source.cx <= 0 || source.cy <= 0 || area.IsEmpty()) return;
		const double scale = std::min(double(area.Width()) / source.cx, double(area.Height()) / source.cy);
		const Size size(max(1, int(source.cx * scale)), max(1, int(source.cy * scale)));
		const Point origin = area.CenterPoint() - Point(size.cx / 2, size.cy / 2);
		draw.DrawImage(origin.x, origin.y, size.cx, size.cy, image);
	}

	struct ModelImageDisplay : Display {
		void Paint(Draw& draw, const Rect& area, const Value& value, Color, Color, dword) const override {
			draw.DrawRect(area, White());
			DrawPreview(draw, area.Deflated(Ctrl::HorzLayoutZoom(14)), Image(value));
		}
	};

	struct TileDisplay : Display {
		void Paint(Draw& draw, const Rect& area, const Value& value, Color ink, Color paper, dword) const override {
			const auto tile = ValueArray(value);
			draw.DrawRect(area, paper);
			const int gap = Ctrl::HorzLayoutZoom(7);
			const Font font = StdFont();
			Rect picture = area.Deflated(gap);
			picture.bottom -= font.GetHeight() + gap;
			if (bool(tile[2])) {
				draw.DrawRect(picture, White());
				DrawPreview(draw, picture.Deflated(gap), Image(tile[1]));
			} else {
				const Image icon = tile[1];
				const int iconSize = Ctrl::HorzLayoutZoom(36);
				const Point center = picture.CenterPoint();
				DrawPreview(draw, RectC(center.x - iconSize / 2, center.y - iconSize / 2,
				                        iconSize, iconSize), icon);
			}
			const String name = tile[0];
			const int width = area.Width() - 2 * gap;
			const int textWidth = min(width, GetTextSize(name, font).cx);
			DrawTextEllipsis(draw, area.left + (area.Width() - textWidth) / 2,
			                 picture.bottom + gap, width, name, "...", font, ink);
		}
	};

	static Value Tile(const String& name, const Image& image, bool rendered = false) {
		ValueArray data;
		data.Add(name);
		data.Add(image);
		data.Add(rendered);
		return data;
	}

	static Image RenderModel(Doc3D& doc, int pixels) {
		Doc3D::ImageParams capture;
		capture.view = Doc3D::ViewIsometric;
		capture.dpi = 96;
		if (Part top = doc.GetTopPart()) {
			if (const auto box = top.GetBoundingBox()) {
				const double extent = std::max({box->x2 - box->x1, box->y2 - box->y1, box->z2 - box->z1});
				if (extent > 0) capture.dpi = int(std::clamp(pixels * 25.4 / extent, 1.0, 1200.0));
			}
		}

		struct TemporaryImage {
			String path = ForceExt(GetTempFileName("Kompas3DPrint-preview-"), ".png");
			~TemporaryImage() { FileDelete(path); }
		} file;
		if (!doc.SaveImage(capture, file.path.ToStd())) return Image();
		const Image image = StreamRaster::LoadFileAny(file.path);
		if (IsNull(image)) return Image();

		// В растре КОМПАСа поля белые. Вписываем в плитку только само изделие.
		Rect bounds(image.GetWidth(), image.GetHeight(), 0, 0);
		for (int y = 0; y < image.GetHeight(); ++y) {
			const RGBA* row = image[y];
			for (int x = 0; x < image.GetWidth(); ++x) {
				const RGBA& pixel = row[x];
				if (pixel.r >= 250 && pixel.g >= 250 && pixel.b >= 250) continue;
				bounds.left = min(bounds.left, x);
				bounds.top = min(bounds.top, y);
				bounds.right = max(bounds.right, x + 1);
				bounds.bottom = max(bounds.bottom, y + 1);
			}
		}
		if (bounds.IsEmpty()) return Image();
		const Size size = bounds.GetSize();
		const double scale = std::min(1.0, double(pixels) / max(size.cx, size.cy));
		if (scale == 1.0) return Crop(image, bounds);
		return Rescale(image, Size(max(1, int(size.cx * scale)), max(1, int(size.cy * scale))), bounds);
	}

	Image CatalogImage(const String& path) {
		const FileTime modified = GetFileTime(path);
		const int64 length = GetFileLength(path);
		const int cached = thumbnails.Find(path);
		if (cached >= 0 && thumbnails[cached].modified == modified && thumbnails[cached].length == length)
			return thumbnails[cached].image;

		Image image;
		try {
			auto model = StandardPartPreview::Open(path);
			image = RenderModel(model->doc, 180);
		} catch (const std::exception& e) {
			RLOG("StandardParts: thumbnail: " << e.what());
		} catch (...) {
			RLOG("StandardParts: thumbnail export failed");
		}
		if (cached < 0 && thumbnails.GetCount() >= 128) thumbnails.Remove(0);
		thumbnails.GetAdd(path) = {modified, length, image};
		return image;
	}

	void LoadNextTile() {
		if (!IsOpen() || !gallery.IsShown()) return;
		const int first = gallery.GetSbPos();
		const int end = min(gallery.GetCount(), first + gallery.GetPageItems() + gallery.GetColumns());
		for (int i = first; i < end; ++i) {
			const int node = gallery.Get(i);
			if (folderNodes.Find(node) >= 0 || loadedTiles.Find(i) >= 0) continue;
			loadedTiles.Add(i);
			const Image image = CatalogImage(AsString(models.Get(node)));
			if (!IsNull(image)) gallery.Set(i, node, Tile(AsString(models.GetValue(node)), image, true));
			break;
		}
	}

	void ShowFolder(int node) {
		ShowModelPane(false);
		gallery.Clear();
		loadedTiles.Clear();
		for (bool folders : {true, false}) {
			for (int i = 0; i < models.GetChildCount(node); ++i) {
				const int child = models.GetChild(node, i);
				if ((folderNodes.Find(child) >= 0) != folders) continue;
				gallery.Add(child, Tile(AsString(models.GetValue(child)), folders ? CtrlImg::Dir() : CtrlImg::File()));
			}
		}
		galleryEmpty.Show(gallery.GetCount() == 0);
		galleryRefresh.Set(-90, [=]() { LoadNextTile(); });
	}

	void ShowModelPane(bool show) {
		gallery.Show(!show);
		galleryEmpty.Hide();
		modelImage.Show(show);
		embodimentLabel.Show(show);
		embodiment.Show(show);
		paramsLabel.Show(show);
		params.Show(show);
		imageStatus.Hide();
	}

	VectorMap<String, double> ReadParams() const {
		VectorMap<String, double> values;
		for (int i = 0; i < params.GetCount() && i < paramVars.GetCount(); ++i) {
			const double value = params.Get(i, 1);
			if (!IsNull(value)) values.Add(paramVars[i], value);
		}
		return values;
	}

	void UpdateModelImage() {
		if (!IsOpen() || !CanAccept()) return;
		Image image;
		try {
			auto model = StandardPartPreview::Open(docPath);
			Doc3D& doc = model->doc;
			if (doc.SetCurrentEmbodiment(~embodiment)) {
				const auto values = ReadParams();
				if (Part top = doc.GetTopPart()) {
					for (int i = 0; i < values.GetCount(); ++i)
						top.SetVariable(values.GetKey(i).ToStd(), values[i]);
				}
				if (doc.Rebuild()) image = RenderModel(doc, 500);
			}
		} catch (const std::exception& e) {
			RLOG("StandardParts: model preview: " << e.what());
		} catch (...) {
			RLOG("StandardParts: model preview export failed");
		}
		modelImage.SetData(image);
		imageStatus.SetLabel(t_("Предпросмотр недоступен"));
		imageStatus.Show(IsNull(image));
	}

	void ScheduleModelImage() {
		modelRefresh.KillSet(170, [=]() { UpdateModelImage(); });
	}

	// Размер из имени исполнения: «M2.5» → 2.5
	static double EmbodimentSize(const String& name) {
		const char* p = name;
		while (*p && !IsDigit(*p)) ++p;
		return *p ? ScanDouble(p) : Null;
	}

	// КОМПАС хранит исполнения не по порядку (базовое всегда последнее), поэтому сортируем по размеру
	static bool EmbodimentLess(const String& a, const String& b) {
		double sa = EmbodimentSize(a);
		double sb = EmbodimentSize(b);
		if (!IsNull(sa) && !IsNull(sb) && sa != sb) return sa < sb;
		return a < b;
	}

	void CloseModel() {
		modelRefresh.Kill();
		preview.reset();
		modelImage.SetData(Image());
		imageStatus.Hide();
		docPath = Null;
		embodiment.Clear();
		params.Clear();
		paramVars.Clear();
	}

	bool CanAccept() const {
		return preview && !IsNull(~embodiment);
	}

	void OpenSelection() {
		galleryRefresh.Kill();
		const int node = models.GetCursor();
		const bool folder = node < 0 || folderNodes.Find(node) >= 0;
		const String path = node < 0 ? String() : AsString(models.Get(node));
		if (!folder && path == docPath) return;
		CloseModel();
		bOk.Disable();
		if (folder) {
			ShowFolder(node < 0 ? 0 : node);
			return;
		}
		ShowModelPane(true);
		try {
			preview = StandardPartPreview::Open(path);
			docPath = path;
			Doc3D& doc = preview->doc;
			Vector<String> names;
			for (int i = 0; i < doc.GetEmbodimentsCount(); ++i)
				names.Add(doc.GetEmbodimentName(i).c_str());
			for (int i : GetSortOrder(names, &StandardPartsSelector::EmbodimentLess))
				embodiment.Add(i, names[i]);

			int restored = -1;
			if (path == lastPath) {
				restored = embodiment.FindKey(lastEmbodiment);
				if (restored < 0 || embodiment.GetValue(restored) != lastEmbodimentLabel)
					restored = embodiment.FindValue(lastEmbodimentLabel);
			}
			if (embodiment.GetCount()) embodiment.SetIndex(restored >= 0 ? restored : 0);
			LoadParams(restored >= 0);
			bOk.Enable(CanAccept());
		} catch (const Kompas3DException& e) {
			CloseModel();
			Kompas3D::Error(e.what());
		}
	}

	// Внешние переменные исполнения. Комментарий «Длина:4,5,6» задаёт название и список значений
	void LoadParams(bool restore = false) {
		params.Clear();
		paramVars.Clear();
		if (!CanAccept()) return;
		Doc3D& doc = preview->doc;
		doc.SetCurrentEmbodiment(~embodiment);
		doc.Rebuild();
		Part top = doc.GetTopPart();
		if (!top) return;
		for (const Part::Variable& v : top.GetVariables(true)) {
			String name = v.name;
			Vector<String> values;
			Vector<String> nameVal = Split(v.comment.c_str(), ':');
			if (nameVal.GetCount() == 2) {
				name = nameVal[0] + "(" + name + ")";
				values = Split(nameVal[1], ',');
			} else {
				values = Split(v.comment.c_str(), ',');
				if (values.GetCount() == 1) {
					values.Clear();
					name = String(v.comment) + "(" + name + ")";
				}
			}
			const String variable = v.name;
			const double value = restore ? lastParams.Get(variable, v.value) : v.value;
			int row = params.GetCount();
			params.Add(name, v.value);
			paramVars.Add(variable);
			if (values.GetCount()) {
				DropList& list = params.CreateCtrl<DropList>(row, 1);
				for (const String& s : values) {
					double d = StrDbl(TrimBoth(s));
					if (!IsNull(d)) list.Add(d, FormatDouble(d));
				}
				if (list.FindKey(v.value) < 0) list.Add(v.value, FormatDouble(v.value));
				list <<= list.HasKey(value) ? value : v.value;
				list.WhenAction = [=]() { ScheduleModelImage(); };
			} else {
				auto& edit = params.CreateCtrl<EditDouble>(row, 1);
				edit <<= value;
				edit.WhenAction = [=]() { ScheduleModelImage(); };
			}
		}
		imageStatus.SetLabel(t_("Подготовка предпросмотра…"));
		imageStatus.Show();
		modelImage.SetData(Image());
		ScheduleModelImage();
	}

	void LoadTree(int parent, const String& folder) {
		FindFile ff;
		if (ff.Search(AppendFileName(folder, "*"))) {
			int count = 0;
			do {
				if (ff.IsFile()) {
					if (ToLower(GetFileExt(ff.GetName())) == ".m3d") {
						String name = ff.GetName();
						name.TrimLast(4);
						models.Add(parent, CtrlImg::File(), ff.GetPath(), name);
						++count;
					}
				} else if (ff.IsFolder()) {
					if (ff.GetName() != "." && ff.GetName() != "..") {
						const int p = models.Add(parent, CtrlImg::Dir(), ff.GetPath(), ff.GetName());
						folderNodes.Add(p);
						LoadTree(p, ff.GetPath());
						++count;
					}
				}
			} while (ff.Next());
			models.Open(parent, count <= 1);
		}
	}

	void OpenGalleryItem() {
		if (gallery.IsCursor()) models.SetCursor(gallery.Get(gallery.GetCursor()));
	}

public:
	StandardPartsSelector() {
		CtrlLayout(*this, t_("Стандартные изделия"));
		Zoomable().Sizeable();
		SetMinSize(Size(HorzLayoutZoom(710), VertLayoutZoom(390)));
		gallery.RowMode().ItemWidth(HorzLayoutZoom(130)).ItemHeight(VertLayoutZoom(146))
		       .NoRoundSize().NoPopUpEx().SetDisplay(Single<TileDisplay>());
		modelImage.SetDisplay(Single<ModelImageDisplay>());
		gallery.WhenLeftDouble = [=]() { OpenGalleryItem(); };
		params.AddColumn(t_("Параметр"));
		params.AddColumn(t_("Значение"));
		bOk.Ok();
		Acceptor(bOk, IDOK);
		bCancel.Cancel();
		Rejector(bCancel, IDCANCEL);
		models.WhenSel = [=]() { OpenSelection(); };
		models.WhenLeftDouble = [=]() {
			if (CanAccept()) AcceptBreak(IDOK);
		};
		embodiment.WhenAction = [=]() { LoadParams(); };
	}

	// Копия модели остаётся открытой до завершения предпросмотра.
	bool Choose(StandardPartChoice& choice) {
		CloseModel();
		galleryRefresh.Kill();
		models.WhenSel.Clear();
		models.Clear();
		folderNodes.Clear();
		const String rootPath = AppendFileName(GetDocumentsFolder(), "Стандартные изделия");
		models.SetRoot(CtrlImg::Dir(), rootPath, t_("Стандартные изделия"));
		folderNodes.Add(0);
		LoadTree(0, rootPath);
		models.Open(0);
		if (lastPath.IsEmpty() || !models.FindSetCursor(lastPath)) models.SetCursor(0);
		OpenSelection();
		models.WhenSel = [=]() { OpenSelection(); };
		const int result = Execute();
		galleryRefresh.Kill();
		modelRefresh.Kill();
		if (result != IDOK || !CanAccept()) {
			CloseModel();
			return false;
		}
		choice.embodiment = ~embodiment;
		choice.title = GetFileTitle(docPath) + " " + AsString(embodiment.GetValue());
		choice.params = ReadParams();
		for (int i = 0; i < choice.params.GetCount(); ++i)
			choice.title << ", " << choice.params.GetKey(i) << "=" << FormatDouble(choice.params[i]);
		choice.path = docPath;
		lastPath = choice.path;
		lastEmbodiment = choice.embodiment;
		lastEmbodimentLabel = embodiment.GetValue();
		lastParams = clone(choice.params);
		choice.preview = std::move(preview);
		CloseModel();
		return true;
	}
};

class InsertModelProc : public Process3D<InsertModelProc> {
public:
	struct : Panel::Tab {
		PropertyButton model {"Выберите модель"};
	} mainTab {"Основные"};

	Face plane{Node(nullptr)};
	Face axis{Node(nullptr)};

	void SetModelName(const std::string& name) {
		modelName = name;
		UpdateSelectionLabel();
	}

	bool OnPlacementChange(Node&& node) override {
		if (node.GetType() != Face::TYPE) return false;
		Face face(std::move(node));
		if (face.IsPlanar()) {
			auto sample = face.GetSample();
			if (!sample || !ToAssemblyCoordinates(face, sample->point, sample->normal)) return false;
			planeSample = sample;
			plane = std::move(face);
		} else if (face.IsCylinder()) {
			auto cylinder = face.GetCylinder();
			if (!cylinder || !ToAssemblyCoordinates(face, cylinder->origin, cylinder->axis) ||
			    Dot(cylinder->axis, cylinder->axis) < 1e-12) return false;
			cylinderAxis = cylinder;
			axis = std::move(face);
		} else {
			return false;
		}
		RefreshPreview();
		return true;
	}

	bool OnFilterObject(Node&& node) override {
		if (node.GetType() != Face::TYPE) return false;
		Face face(std::move(node));
		return face.IsCylinder() || face.IsPlanar();
	}

	std::optional<Part::Placement> SelectedPlacement() const {
		if (!planeSample || !cylinderAxis) return std::nullopt;
		const Point& normal = planeSample->normal;
		const double alongNormal = Dot(cylinderAxis->axis, normal);
		if (std::abs(std::abs(alongNormal) - 1.0) > 1e-5) return std::nullopt;
		const double distance = Dot(Difference(planeSample->point, cylinderAxis->origin), normal) / alongNormal;
		return Placement(Offset(cylinderAxis->origin, cylinderAxis->axis, distance), normal);
	}

	void ResetAxis() {
		axis = Face(Node(nullptr));
		cylinderAxis.reset();
	}

	void CancelPreviewRefresh() {
		previewRefresh.Kill();
		lastPreviewOrigin.reset();
	}

	void RefreshPreview() {
		previewRefresh.KillPost([this]() {
			UpdateSelectionLabel();
			lastPreviewOrigin.reset();
			UpdatePreview();
			if (!planeSample || !cylinderAxis) {
				previewRefresh.Set(-16, [this]() { UpdatePreview(); });
			}
		});
	}

private:
	using Point = Vertex::Point3D;
	std::string modelName;
	std::optional<Face::Sample> planeSample;
	std::optional<Face::Cylinder> cylinderAxis;
	TimeCallback previewRefresh;
	std::optional<Point> lastPreviewOrigin;

	void UpdateSelectionLabel() {
		const char* status = "";
		if (planeSample && cylinderAxis) {
			status = SelectedPlacement() ? " — обе грани выбраны" : " — грани несовместимы";
		} else if (planeSample) {
			status = " — плоскость выбрана";
		} else if (cylinderAxis) {
			status = " — ось выбрана";
		}
		mainTab.model.SetName(modelName + status);
	}

	std::optional<Part::Placement> CursorPlacement() {
		if (planeSample && cylinderAxis) return SelectedPlacement();
		const auto ray = GetCursorRay();
		if (!ray) return std::nullopt;

		if (planeSample) {
			const auto& surface = *planeSample;
			const double denominator = Dot(ray->direction, surface.normal);
			if (std::abs(denominator) < 1e-6) return std::nullopt;
			const double distance = Dot(Difference(surface.point, ray->origin), surface.normal) / denominator;
			return Placement(Offset(ray->origin, ray->direction, distance), surface.normal);
		}
		if (cylinderAxis) {
			const auto& cylinder = *cylinderAxis;
			const Point offset = Difference(ray->origin, cylinder.origin);
			// Ближайшая к лучу курсора точка на оси отверстия.
			const double directionSquared = Dot(ray->direction, ray->direction);
			const double projection = Dot(ray->direction, cylinder.axis);
			const double denominator = directionSquared - projection * projection;
			if (denominator < 1e-6) return std::nullopt;
			const double distance = (directionSquared * Dot(offset, cylinder.axis) -
			                         projection * Dot(offset, ray->direction)) / denominator;
			return Placement(Offset(cylinder.origin, cylinder.axis, distance), cylinder.axis);
		}
		return Placement(ray->origin, Point{0, 0, 1});
	}

	void UpdatePreview() {
		try {
			const auto placement = CursorPlacement();
			if (!placement) return;
			if (lastPreviewOrigin) {
				const Point delta = Difference(*lastPreviewOrigin, placement->origin);
				if (Dot(delta, delta) < 1e-8) return;
			}
			if (SetPreviewPlacement(*placement)) lastPreviewOrigin = placement->origin;
		} catch (const Kompas3DException& e) {
			CancelPreviewRefresh();
			Kompas3D::Error(e.what());
		}
	}

	static Point Difference(const Point& a, const Point& b) {
		return {a.x - b.x, a.y - b.y, a.z - b.z};
	}

	static Point Offset(const Point& origin, const Point& direction, double distance) {
		return {origin.x + distance * direction.x, origin.y + distance * direction.y,
		        origin.z + distance * direction.z};
	}

	static double Dot(const Point& a, const Point& b) {
		return a.x * b.x + a.y * b.y + a.z * b.z;
	}

	static Point Cross(const Point& a, const Point& b) {
		return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
	}

	static Part::Placement Placement(const Point& origin, const Point& z) {
		Point y = Cross(z, std::abs(z.x) < 0.9 ? Point{1, 0, 0} : Point{0, 1, 0});
		const double length = std::sqrt(Dot(y, y));
		y = {y.x / length, y.y / length, y.z / length};
		return {origin, Cross(y, z), y, z};
	}
};

// Изделие выбирается в окне до запуска процесса, фантом ставится до запуска. Процесс живёт
// до отмены: после вставки можно выбрать следующее отверстие, другое изделие меняет фантом
class StandardParts {
	StandardPartsSelector selector;
	InsertModelProc* proc = nullptr;
	// Копии должны пережить процесс и его фантом.
	Array<StandardPartChoice> choices;
	Doc3D doc;
	StandardPartChoice* choice = nullptr;
	Part part; // фантом: деталь выбранного исполнения
	// После proc->Stop() КОМПАС присылает событие кнопки 2 — его нельзя принять за выход из команды
	int pendingStops = 0;

public:
	void Start() {
		try {
			StartProc();
		} catch (const Kompas3DException& e) {
			Kompas3D::Error(e.what());
		}
	}

private:
	void CloseDocs() {
		choices.Clear();
		choice = nullptr;
	}

	// Объект живёт между вызовами команды — сбрасываем состояние прошлого вызова
	void Reset() {
		part = Part();
		CloseDocs();
		pendingStops = 0;
	}

	bool Choose() {
		StandardPartChoice& c = choices.Add();
		if (!selector.Choose(c)) {
			choices.Drop();
			return false;
		}
		choice = &c;
		// Значения параметров записываем в модель до того, как взять деталь исполнения для фантома
		Doc3D& model = c.preview->doc;
		model.SetCurrentEmbodiment(c.embodiment);
		Part top = model.GetTopPart();
		for (int i = 0; i < c.params.GetCount(); ++i) {
			bool set = top && top.SetVariable(c.params.GetKey(i).ToStd(), c.params[i]);
			RLOG("StandardParts: set " << c.params.GetKey(i) << " = " << c.params[i] << ": " << set);
		}
		bool rebuilt = model.Rebuild();
		part = model.GetEmbodiment(c.embodiment);
		RLOG("StandardParts: " << c.title << ", rebuild " << rebuilt << ", part " << (bool)part);
		for (const Part::Variable& v : part.GetVariables(true)) {
			RLOG("StandardParts: phantom " << v.name << " = " << v.value);
		}
		return true;
	}

	void NewProcess() {
		proc =&doc.CreatePorcess<InsertModelProc>(); // прежний процесс удаляется здесь
		proc->SetCaption("Стандартные изделия");
		if (choice) proc->SetModelName(choice->title.ToStd());
		SetupHandlers();
		SetPreviewModel();
		bool run = proc->Run(false, false);
		proc->RefreshPreview();
		RLOG("StandardParts: new process, phantom " << (bool)part << ", run " << run);
	}

	// Перезапуск процесса с текущим фантомом: при смене изделия и после вставки — без него
	// процесс перестаёт реагировать на выбор граней. Работает только из обработчика события
	// КОМПАС; новый процесс, созданный не из команды, получает «мёртвый» фантом
	void StopForRestart() {
		proc->CancelPreviewRefresh();
		++pendingStops;
		proc->Stop();
	}

	void SetPreviewModel() {
		if (part && !proc->SetPreviewModel(part)) {
			Kompas3D::Error("Не могу отобразить предпросмотр стандартного изделия");
		}
	}

	void RestartWithPhantom() {
		bool run = proc->Run(false, true);
		proc->RefreshPreview();
		RLOG("StandardParts: restart with phantom, run " << run);
	}

	void SetupHandlers() {
		proc->mainTab.model.WhenClick = [=]() {
			try {
				if (!Choose()) return;
				if (choice) proc->SetModelName(choice->title.ToStd());
				StopForRestart();
				SetPreviewModel();
				RestartWithPhantom();
			} catch (const Kompas3DException& e) {
				Kompas3D::Error(e.what());
			}
		};

		proc->WhenButtonClick = [=](int buttonId) {
			RLOG("StandardParts: button " << buttonId << ", plane " << (bool)proc->plane
			     << ", axis " << (bool)proc->axis);
			if (buttonId == 1) {
				try {
					if (!part || !choice) return false;
					const auto at = proc->SelectedPlacement();
					if (!at) return false;
					StopForRestart();
					const bool hasParameters = !choice->params.IsEmpty();
					// Компонент из файла каталога штатной вставкой API7. Вставка детали другого документа
					// (AddPart → SetPartFromFile) работает, но сопряжения такого компонента появляются
					// в дереве только после переоткрытия сборки
					if (Part newPart = doc.AddComponent(choice->path.ToStd(), choice->embodiment)) {
						for (int i = 0; i < choice->params.GetCount(); ++i) {
							newPart.SetVariable(choice->params.GetKey(i).ToStd(), choice->params[i]);
						}
						if (hasParameters) newPart.Rebuild();
						// Компонент встаёт в начало координат — ставим его туда, где стоял фантом
						bool placed = newPart.SetPlacement(*at);
						bool planeOk = doc.AddMateConstraint(MateCoincidence, proc->plane,
								newPart.GetPlaneXOY(), MateDirSame, MateFixedNone);
						bool axisOk = doc.AddMateConstraint(MateConcentric, proc->axis,
								newPart.GetAxisOZ(), MateDirUndefined, MateFixedNone);
						// Перестроение обновляет геометрию вставок одного исполнения с разными параметрами.
						if (hasParameters) doc.Rebuild();
						RLOG("StandardParts: inserted, placed " << placed
						     << ", plane mate " << planeOk << ", axis mate " << axisOk);
					} else {
						RLOG("StandardParts: AddComponent failed " << choice->path);
					}
					proc->ResetAxis();
					RestartWithPhantom();
				} catch (const Kompas3DException& e) {
					Kompas3D::Error(e.what());
				}
				// false — процесс не завершается: можно выбрать следующее отверстие и вставить снова
				return false;
			}
			// Событие от нашей же остановки процесса при смене изделия
			if (pendingStops > 0) {
				--pendingStops;
				return true;
			}
			// Выход из команды. КОМПАС завершает процесс после выхода из обработчика, а фантом —
			// деталь открытой модели: закрытие модели до этого портит сборку, и она падает при сохранении.
			// Поэтому всё освобождаем отложенно, когда процесс уже завершён
			proc->CancelPreviewRefresh();
			InsertModelProc* p = proc;
			PostCallback([=]() {
				if (p == proc) Release();
			});
			return true;
		};
	}

	// Сначала объект процесса (отписка от событий, фантом), затем модели изделий
	void Release() {
		part = Part();
		proc = nullptr;
		doc = Doc3D();
		CloseDocs();
		pendingStops = 0;
		RLOG("StandardParts: released");
	}

	void StartProc() {
		//if (!Kompas3D::Connect()) return;
		doc = std::move(Kompas3D::GetActiveDocument3D()); // прежний процесс удаляется здесь
		proc = nullptr;
		Reset();
		if (!doc) return;
		if (!Choose()) return;
		NewProcess();
	}
};

#endif
