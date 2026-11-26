import 'package:flutter_test/flutter_test.dart';
import 'package:plezy/utils/stereo_layout.dart';

void main() {
  StereoLayout detect(String s) => detectStereoLayout([s]);

  group('side-by-side', () {
    for (final name in [
      '/media/DT/Films/avatar h sbs/avatar 3d h-sbs.mkv',
      '/media/DT/Films/Piranha h sbs/Piranha h-sbs.mkv',
      '/media/DT/Films/Predator SBS/Predator 3D SBS.mkv',
      '/media/DT/Films/PROMETHEUS SBS/PROMETHEUS 3D (SBS).mkv',
      '/media/DT/Films/Gravity SBS TrueFr/Gravity 3D- SBS TrueFr.mkv',
      '/media/DT/Films/TITANIC SBS partie 1/TITANIC 3D SBS partie 1.mkv',
      'Avatar.2009.3D.HSBS.1080p.BluRay.mkv',
      'Avatar.2009.3D.Half-SBS.1080p.mkv',
    ]) {
      test(name, () => expect(detect(name), StereoLayout.sideBySide));
    }
  });

  group('top/bottom', () {
    for (final name in [
      '/media/DT/Films/Avatar half TB (2009)/Avatar 3D half TB (2009)Fre.Eng.Taotseu.mkv',
      'Gravity.2013.3D.H-OU.1080p.mkv',
      'Gravity.2013.3D.HOU.1080p.mkv',
      'Gravity.2013.3D.Half-OU.mkv',
      'Gravity 2013 3D TAB.mkv',
    ]) {
      test(name, () => expect(detect(name), StereoLayout.topBottom));
    }
  });

  group('not tagged', () {
    for (final name in [
      // Titles that say 3D but are the 2D release.
      '/media/DT/Films/Saw 3D (2010)/Saw VII (2010).mkv',
      '/media/DT/Films/Jackass 3D (2010)/Jackass 3d (2010).avi',
      '/media/DT/Films/Silent Hill - Revelation 3D (2012)/Silent Hill 2 - Révélation.mkv',
      "How It's Made (2001) - S25E05 - Precast Concrete Walls; 3D Printers.mkv",
      // French "ou", and words that merely contain a tag.
      '/media/DT/Films/Tout ou rien (2015)/Tout ou rien.mkv',
      'The Glass House Revisited.avi',
      'Subsonic.mkv',
      'Desperate.Housewives.S01E01.mkv',
    ]) {
      test(name, () => expect(detect(name), StereoLayout.unknown));
    }
  });

  test('checks each text in turn', () {
    expect(detectStereoLayout([null, '', 'Avatar', 'Avatar 3D H-SBS']), StereoLayout.sideBySide);
  });
}
