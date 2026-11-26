/// How a 3D film packs both eyes into one frame, as far as its name says.
///
/// The headset's immersive player shows each eye its own half of the frame,
/// but nothing in the stream reliably says which layout a file uses: MKV has a
/// StereoMode field, but rips rarely set it and mpv does not expose it. File
/// names do say, consistently, because 3D releases are named for exactly
/// this -- `Avatar 3D H-SBS`, `Gravity 3D SBS`, `Avatar 3D half TB`.
enum StereoLayout {
  /// No layout tag. Not the same as 2D: a viewer's own choice for the film
  /// still applies, where a positive 2D answer would not leave room for one.
  unknown,
  sideBySide,
  topBottom,
}

// A tag only counts as a whole token: `sbs` inside a word means nothing.
// Separators are whatever release names use between words.
const _sep = r'(?:^|$|[\s._\-()\[\]{}+,/])';

// Unambiguous on their own: no title contains these as words.
final _sideBySide = RegExp('(?<=$_sep)(?:h-?sbs|half-?sbs|f-?sbs|full-?sbs|sbs|3d-?sbs)(?=$_sep)', caseSensitive: false);
final _topBottomStrong = RegExp(
  '(?<=$_sep)(?:h-?ou|half-?ou|h-?tab|half-?tab|half-?tb|full-?ou|full-?tab|3d-?(?:ou|tab|tb))(?=$_sep)',
  caseSensitive: false,
);
// `ou` is French for "or", `tb` and `tab` turn up in ordinary names. Counted
// only alongside an explicit 3D marker.
final _topBottomWeak = RegExp('(?<=$_sep)(?:ou|tb|tab|top-?bottom|over-?under)(?=$_sep)', caseSensitive: false);
final _threeD = RegExp('(?<=$_sep)3d(?=$_sep)', caseSensitive: false);

/// The layout [texts] name, checked in order -- usually the file path first,
/// then the title and edition. `3D` alone is not enough: plenty of films are
/// called `... 3D` and are on the shelf as their 2D release.
StereoLayout detectStereoLayout(Iterable<String?> texts) {
  for (final raw in texts) {
    if (raw == null || raw.isEmpty) continue;
    // Spaces as separators too, so "half TB" and "half-TB" read alike.
    final text = raw.replaceAll(RegExp(r'(?<=\bhalf|\bfull|\bh|\b3d) (?=sbs|ou|tab|tb\b)', caseSensitive: false), '-');
    if (_sideBySide.hasMatch(text)) return StereoLayout.sideBySide;
    if (_topBottomStrong.hasMatch(text)) return StereoLayout.topBottom;
    if (_threeD.hasMatch(text) && _topBottomWeak.hasMatch(text)) return StereoLayout.topBottom;
  }
  return StereoLayout.unknown;
}
