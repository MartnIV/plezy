import 'package:flutter_test/flutter_test.dart';
import 'package:plezy/media/media_part.dart';
import 'package:plezy/media/media_version.dart';

void main() {
  MediaVersion version(String resolution, String codec, String container, {String id = ''}) {
    return MediaVersion(id: id, videoResolution: resolution, videoCodec: codec, container: container);
  }

  group('MediaVersion.findMatchingIndex', () {
    test('exact match globally outranks an earlier resolution+codec match', () {
      final versions = [version('1080', 'h264', 'mp4'), version('4k', 'hevc', 'mkv')];

      expect(MediaVersion.findMatchingIndex(versions, {'1080:h264:mkv', '4k:hevc:mkv'}), 1);
    });

    test('exact match globally outranks an earlier resolution-only match', () {
      final versions = [version('1080', 'vp9', 'mp4'), version('4k', 'hevc', 'mkv')];

      expect(MediaVersion.findMatchingIndex(versions, {'1080:h264:avi', '4k:hevc:mkv'}), 1);
    });

    test('resolution+codec globally outranks an earlier resolution-only match', () {
      final versions = [version('1080', 'vp9', 'mp4'), version('4k', 'hevc', 'mp4')];

      expect(MediaVersion.findMatchingIndex(versions, {'1080:h264:avi', '4k:hevc:mkv'}), 1);
    });

    test('skips malformed signatures without blocking a later valid exact match', () {
      final versions = [version('1080', 'h264', 'mkv')];

      expect(MediaVersion.findMatchingIndex(versions, {'malformed', '1080:h264:mkv'}), 0);
      expect(MediaVersion.findMatchingIndex(versions, {'malformed', 'also:malformed'}), isNull);
    });

    test('earlier accepted signature wins a same-tier tie even with a later candidate', () {
      final versions = [version('4k', 'hevc', 'mp4'), version('1080', 'h264', 'mp4')];

      expect(MediaVersion.findMatchingIndex(versions, {'1080:h264:mkv', '4k:hevc:mkv'}), 1);
    });

    test('retains valid three-field signatures with empty fields', () {
      const versions = [MediaVersion(id: 'empty')];

      expect(MediaVersion.findMatchingIndex(versions, {'::'}), 0);
    });

    test('earlier candidate wins when one signature has multiple same-tier matches', () {
      final versions = [version('1080', 'h264', 'mp4'), version('1080', 'h264', 'avi')];

      expect(MediaVersion.findMatchingIndex(versions, {'1080:h264:mkv'}), 0);
    });

    test('singleton signatures retain exact then codec then resolution priority', () {
      final resolutionOnly = version('1080', 'vp9', 'mp4');
      final resolutionAndCodec = version('1080', 'h264', 'mp4');
      final exact = version('1080', 'h264', 'mkv');
      const accepted = {'1080:h264:mkv'};

      expect(MediaVersion.findMatchingIndex([resolutionOnly, resolutionAndCodec, exact], accepted), 2);
      expect(MediaVersion.findMatchingIndex([resolutionOnly, resolutionAndCodec], accepted), 1);
      expect(MediaVersion.findMatchingIndex([resolutionOnly], accepted), 0);
    });

    test('returns null for empty candidates or accepted signatures', () {
      final candidate = version('1080', 'h264', 'mkv');

      expect(MediaVersion.findMatchingIndex(const [], {'1080:h264:mkv'}), isNull);
      expect(MediaVersion.findMatchingIndex([candidate], const {}), isNull);
    });
  });

  group('fileLabel and 3D labels', () {
    MediaVersion version(List<String?> files) => MediaVersion(
      id: '1',
      videoResolution: '1080',
      videoCodec: 'h264',
      container: 'mkv',
      parts: [for (final (i, f) in files.indexed) MediaPart(id: '$i', file: f)],
    );

    test('names the file without its folder', () {
      expect(version(['/media/DT/Films/avatar h sbs/avatar 3d h-sbs.mkv']).fileLabel, 'avatar 3d h-sbs.mkv');
    });

    test('counts extra parts', () {
      expect(version(['/a/Titanic pt1.mkv', '/a/Titanic pt2.mkv']).fileLabel, 'Titanic pt1.mkv (+1)');
    });

    test('is null when the server hides paths', () {
      expect(version([null]).fileLabel, isNull);
      expect(version([]).fileLabel, isNull);
    });

    test('prefixes the 3D layout', () {
      expect(version(['/x/avatar 3d h-sbs.mkv']).displayLabel, startsWith('3D SBS · '));
      expect(version(['/x/Avatar 3D half TB (2009).mkv']).displayLabel, startsWith('3D TB · '));
      expect(version(['/x/Avatar.2009.2160p.mkv']).displayLabel, isNot(contains('3D')));
    });
  });
}
