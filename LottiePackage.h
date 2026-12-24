// Lottie のファイルを、 それだけで完結した JSON にして取り出す
//
//  - dotLottie (zip。 v1 / v2) は、 中のアニメーション 1 本と、 そこから参照する画像・フォントを取り出す
//  - 素の JSON は、 外部の画像・フォントを吉里吉里のストレージから読む
//
// ThorVG の素材の問い合わせ (Picture::resolver) は作業スレッドから来るので使わない。
// ストレージの読み込みは、 すべて load() を呼んだスレッド (メインスレッド) で済ませる。
#pragma once

#include "ncbind.hpp"
#include <string>
#include <vector>

struct LottiePackage
{
	std::vector<char> json;               // 画像を埋め込み済みの JSON
	std::vector<std::string> animations;  // 入っているアニメーションの id (zip のときだけ)
	std::string animation;                // 取り出した id (同上)

	// path: 解決済みのストレージ名。 id: アニメーションの id (空なら manifest の指定か先頭)
	bool load(const ttstr &path, const std::string &id);
};
