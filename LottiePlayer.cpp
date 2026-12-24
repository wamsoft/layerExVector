// LottiePlayer: Lottie アニメーション (Bodymovin の JSON) の再生
//
// 読み込みと描画は ThorVG の Lottie ローダ。 ここが持つのは時間の管理と
// レイヤへの書き込みだけ。 描画デバイスには依存しない (CPU で描いてレイヤへ渡す)。

#include "ncbind.hpp"
#include <thorvg.h>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "thorvg/src/loaders/lottie/thorvg_lottie.h"
#include "LottiePackage.h"

class LottiePlayer
{
public:
	LottiePlayer() {}
	~LottiePlayer() { close(); }

	// open(filename, animation=void): animation は dotLottie (zip) の中のアニメーションの id
	static tjs_error TJS_INTF_METHOD openCallback(tTJSVariant *result, tjs_int count, tTJSVariant **param, LottiePlayer *self)
	{
		if (count < 1) return TJS_E_BADPARAMCOUNT;
		const ttstr filename(*param[0]);
		const ttstr id(count > 1 && param[1]->Type() != tvtVoid ? ttstr(*param[1]) : ttstr());
		const bool ok = self->open(filename, id);
		if (result) *result = ok;
		return TJS_S_OK;
	}

	bool open(const ttstr &filename, const ttstr &id)
	{
		close();

		const ttstr path = TVPGetPlacedPath(filename);
		if (path.IsEmpty()) return false;
		LottiePackage package;
		if (!package.load(path, toUtf8(id))) return false;

		anim = tvg::LottieAnimation::gen();
		if (!anim) return false;
		tvg::Picture *pic = anim->picture();
		if (pic->load(package.json.data(), (uint32_t)package.json.size(), "lottie+json", nullptr, true) != tvg::Result::Success ||
			pic->size(&origWidth, &origHeight) != tvg::Result::Success ||
			!(anim->totalFrame() > 0) || !(anim->duration() > 0)) {
			close();
			return false;
		}
		// float の誤差 (120.000007 など) が残ると終端のコマが 1 つ増えるので丸める
		totalFrame = std::round(anim->totalFrame() * 1000.0) / 1000.0;
		fps = std::round(totalFrame / anim->duration() * 1000.0) / 1000.0;
		if (!(totalFrame > 0) || !(fps > 0)) {
			close();
			return false;
		}
		segBegin = 0;
		segEnd = totalFrame;
		animations = package.animations;
		animation = package.animation;
		canvas = tvg::SwCanvas::gen();
		if (!canvas || canvas->add(pic) != tvg::Result::Success) {
			close();
			return false;
		}
		setSize((tjs_int)std::ceil(origWidth), (tjs_int)std::ceil(origHeight));
		return true;
	}

	void close()
	{
		// canvas は picture を参照しているので先に消す
		delete canvas;
		canvas = nullptr;
		delete anim;
		anim = nullptr;
		pixels.clear();
		animations.clear();
		animation.clear();
		playing = false;
		width = height = 0;
		origWidth = origHeight = 0;
		totalFrame = fps = segBegin = segEnd = 0;
		current = 0;
		shown = -1;
	}

	// ---- 大きさ。 縦横比は保たず、 指定の大きさへ引き伸ばす
	void setSize(tjs_int w, tjs_int h)
	{
		if (!anim || w <= 0 || h <= 0 || (w == width && h == height)) return;
		width = w;
		height = h;
		canvas->sync();
		pixels.assign((size_t)w * h, 0);
		targetSpace = tvg::ColorSpace::Unknown;   // 次の render で描画先を設定し直す
		anim->picture()->size((float)w, (float)h);
	}
	tjs_int getWidth() const { return width; }
	void setWidth(tjs_int w) { setSize(w, height); }
	tjs_int getHeight() const { return height; }
	void setHeight(tjs_int h) { setSize(width, h); }
	tjs_int getOrigWidth() const { return (tjs_int)std::ceil(origWidth); }
	tjs_int getOrigHeight() const { return (tjs_int)std::ceil(origHeight); }

	// ---- 再生
	void play()
	{
		if (!anim) return;
		if (current >= toMs(segEnd)) current = toMs(segBegin);
		playing = true;
	}
	void stop() { playing = false; }

	// 時間を進める。 絵が変わったら true
	bool progress(double ms)
	{
		if (!anim || !playing) return false;
		const double begin = toMs(segBegin), end = toMs(segEnd);
		if (ms > 0) current += ms;
		if (current >= end) {
			if (loop) {
				current = begin + std::fmod(current - begin, end - begin);
			} else {
				current = end;
				playing = false;
			}
		}
		return updateFrame();
	}

	double getCurrent() const { return current; }
	void setCurrent(double ms)
	{
		if (!anim) return;
		current = clamp(ms, 0, toMs(totalFrame));
		updateFrame();
	}
	double getFrame() const { return shown < 0 ? 0 : shown; }
	void setFrame(double f) { if (anim) setCurrent(toMs(f)); }

	bool getLoop() const { return loop; }
	void setLoop(bool v) { loop = v; }
	bool getSubframe() const { return subframe; }
	void setSubframe(bool v) { subframe = v; }
	bool isPlaying() const { return playing; }
	double getFPS() const { return fps; }
	double getTotalFrame() const { return totalFrame; }
	double getDuration() const { return anim ? toMs(totalFrame) : 0; }

	// ---- 区間
	bool setSegment(double begin, double end)
	{
		if (!anim) return false;
		begin = clamp(begin, 0, totalFrame);
		end   = clamp(end,   0, totalFrame);
		if (!(begin < end)) return false;
		segBegin = begin;
		segEnd = end;
		current = toMs(begin);
		updateFrame();
		return true;
	}
	void clearSegment()
	{
		segBegin = 0;
		segEnd = totalFrame;
	}
	double getSegmentBegin() const { return segBegin; }
	double getSegmentEnd() const { return segEnd; }
	bool setMarker(const tjs_char *name)
	{
		if (!anim || !name) return false;
		const ttstr target(name);
		for (uint32_t i = 0, n = anim->markersCnt(); i < n; i++) {
			float b = 0, e = 0;
			const char *m = anim->marker(i, &b, &e);
			// 長さの無いマーカー (位置だけの印) は、 そこから最後まで
			if (m && fromUtf8(m) == target) return setSegment(b, e > b ? e : totalFrame);
		}
		return false;
	}
	tTJSVariant getMarkers() const
	{
		ncbArrayAccessor list;
		if (anim) {
			for (uint32_t i = 0, n = anim->markersCnt(); i < n; i++) {
				float b = 0, e = 0;
				const char *m = anim->marker(i, &b, &e);
				ncbDictionaryAccessor d;
				d.SetValue(TJS_W("name"), m ? fromUtf8(m) : ttstr());
				d.SetValue(TJS_W("begin"), (tTVReal)b);
				d.SetValue(TJS_W("end"), (tTVReal)e);
				list.SetValue((tjs_int32)i, tTJSVariant(d, d));
			}
		}
		return tTJSVariant(list, list);
	}

	// ---- dotLottie (zip) の中のアニメーション。 素の JSON では空
	ttstr getAnimation() const { return fromUtf8(animation.c_str()); }
	tTJSVariant getAnimations() const
	{
		ncbArrayAccessor list;
		for (size_t i = 0; i < animations.size(); i++) {
			list.SetValue((tjs_int32)i, fromUtf8(animations[i].c_str()));
		}
		return tTJSVariant(list, list);
	}

	// ---- 描画: render(layer, left=0, top=0)
	// レイヤの width x height の範囲を上書きする
	static tjs_error TJS_INTF_METHOD renderCallback(tTJSVariant *result, tjs_int count, tTJSVariant **param, LottiePlayer *self)
	{
		if (count < 1) return TJS_E_BADPARAMCOUNT;
		if (param[0]->Type() != tvtObject || !param[0]->AsObjectNoAddRef() ||
			param[0]->AsObjectNoAddRef()->IsInstanceOf(0, 0, 0, TJS_W("Layer"), param[0]->AsObjectNoAddRef()) != TJS_S_TRUE) {
			TVPThrowExceptionMessage(TJS_W("LottiePlayer.render: not a Layer"));
		}
		const bool ok = self->render(param[0]->AsObjectNoAddRef(),
			count > 1 && param[1]->Type() != tvtVoid ? (tjs_int)param[1]->AsInteger() : 0,
			count > 2 && param[2]->Type() != tvtVoid ? (tjs_int)param[2]->AsInteger() : 0);
		if (result) *result = ok;
		return TJS_S_OK;
	}

private:
	tvg::LottieAnimation *anim = nullptr;
	tvg::SwCanvas *canvas = nullptr;
	std::vector<uint32_t> pixels;
	tvg::ColorSpace targetSpace = tvg::ColorSpace::Unknown;
	std::vector<std::string> animations;
	std::string animation;
	tjs_int width = 0, height = 0;
	float origWidth = 0, origHeight = 0;
	double totalFrame = 0, fps = 0;
	double segBegin = 0, segEnd = 0;   // 再生区間 (フレーム。 segEnd は含まない)
	double current = 0;                // 全体の先頭からの時刻 (ミリ秒)
	double shown = -1;                 // いま表示しているフレーム
	bool playing = false, loop = false, subframe = false;

	static double clamp(double v, double lo, double hi) { return v < lo ? lo : v > hi ? hi : v; }
	double toMs(double frame) const { return frame * 1000.0 / fps; }

	static ttstr fromUtf8(const char *s)
	{
		const tjs_int len = TVPUtf8ToWideCharString(s, nullptr);
		if (len <= 0) return ttstr();
		std::vector<tjs_char> buf((size_t)len + 1, 0);
		TVPUtf8ToWideCharString(s, buf.data());
		return ttstr(buf.data());
	}

	static std::string toUtf8(const ttstr &s)
	{
		const tjs_int len = TVPWideCharToUtf8String(s.c_str(), nullptr);
		if (len <= 0) return std::string();
		std::vector<char> buf((size_t)len + 1, 0);
		TVPWideCharToUtf8String(s.c_str(), buf.data());
		return std::string(buf.data());
	}

	bool updateFrame()
	{
		// ms との往復で 2.9999… になったぶんを切り捨てないよう少し足す
		double f = current * fps / 1000.0 + 1e-6;
		if (!subframe) f = std::floor(f);
		// 終端ちょうどは最後の絵に止める
		const double last = std::ceil(current <= toMs(segEnd) ? segEnd : totalFrame) - 1;
		if (f > last) f = last;
		if (f < 0) f = 0;
		if (f == shown) return false;
		shown = f;
		canvas->sync();
		anim->frame((float)f);
		return true;
	}

	static tTVInteger intProp(iTJSDispatch2 *obj, const tjs_char *name)
	{
		tTJSVariant v;
		if (TJS_FAILED(obj->PropGet(0, name, nullptr, &v, obj))) {
			TVPThrowExceptionMessage(TJS_W("LottiePlayer.render: cannot read the layer property: %1"), name);
		}
		return v.AsInteger();
	}

	bool render(iTJSDispatch2 *layer, tjs_int left, tjs_int top)
	{
		if (!anim || pixels.empty()) return false;
		if (shown < 0) updateFrame();

		// 加算αのレイヤは α を掛け済みの画素、 それ以外は掛けていない画素を持つ
		const tvg::ColorSpace space = intProp(layer, TJS_W("type")) == ltAddAlpha ?
			tvg::ColorSpace::ARGB8888 : tvg::ColorSpace::ARGB8888S;
		if (space != targetSpace) {
			canvas->sync();
			if (canvas->target(pixels.data(), width, width, height, space) != tvg::Result::Success) return false;
			targetSpace = space;
		}
		canvas->update();
		const bool drawn = canvas->draw(true) == tvg::Result::Success;
		canvas->sync();
		if (!drawn) return false;

		const tjs_int iw = (tjs_int)intProp(layer, TJS_W("imageWidth"));
		const tjs_int ih = (tjs_int)intProp(layer, TJS_W("imageHeight"));
		const tjs_int x0 = left < 0 ? 0 : left, x1 = left + width  < iw ? left + width  : iw;
		const tjs_int y0 = top  < 0 ? 0 : top,  y1 = top  + height < ih ? top  + height : ih;
		if (x0 >= x1 || y0 >= y1) return true;
		tjs_uint8 *buf = reinterpret_cast<tjs_uint8 *>((tjs_intptr_t)intProp(layer, TJS_W("mainImageBufferForWrite")));
		const ptrdiff_t pitch = (ptrdiff_t)intProp(layer, TJS_W("mainImageBufferPitch"));
		if (!buf) return false;
		for (tjs_int y = y0; y < y1; y++) {
			std::memcpy(buf + y * pitch + x0 * 4,
				pixels.data() + (size_t)(y - top) * width + (x0 - left), (size_t)(x1 - x0) * 4);
		}
		tTJSVariant v[4] = { x0, y0, x1 - x0, y1 - y0 };
		tTJSVariant *pv[4] = { v, v + 1, v + 2, v + 3 };
		layer->FuncCall(0, TJS_W("update"), nullptr, nullptr, 4, pv, layer);
		return true;
	}
};

NCB_REGISTER_CLASS(LottiePlayer) {
	NCB_CONSTRUCTOR(());
	RawCallback("open", &Class::openCallback, 0);
	NCB_METHOD(close);
	NCB_METHOD(setSize);
	NCB_PROPERTY(width, getWidth, setWidth);
	NCB_PROPERTY(height, getHeight, setHeight);
	NCB_PROPERTY_RO(origWidth, getOrigWidth);
	NCB_PROPERTY_RO(origHeight, getOrigHeight);
	NCB_METHOD(play);
	NCB_METHOD(stop);
	NCB_METHOD(progress);
	NCB_PROPERTY(current, getCurrent, setCurrent);
	NCB_PROPERTY(frame, getFrame, setFrame);
	NCB_PROPERTY(loop, getLoop, setLoop);
	NCB_PROPERTY(subframe, getSubframe, setSubframe);
	NCB_PROPERTY_RO(playing, isPlaying);
	NCB_PROPERTY_RO(fps, getFPS);
	NCB_PROPERTY_RO(totalFrame, getTotalFrame);
	NCB_PROPERTY_RO(duration, getDuration);
	NCB_PROPERTY_RO(markers, getMarkers);
	NCB_PROPERTY_RO(animations, getAnimations);
	NCB_PROPERTY_RO(animation, getAnimation);
	NCB_METHOD(setSegment);
	NCB_METHOD(clearSegment);
	NCB_PROPERTY_RO(segmentBegin, getSegmentBegin);
	NCB_PROPERTY_RO(segmentEnd, getSegmentEnd);
	NCB_METHOD(setMarker);
	RawCallback("render", &Class::renderCallback, 0);
};
