"""Run the firmware's WAV playback methods with deterministic HTTP and I2S fixtures."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile


def run_fixture(compiler, source_root, arguments=()):
    test_dir = Path(__file__).resolve().parent
    decoder_dir = source_root / 'lib' / 'ESP32-audioI2S' / 'src'
    decoder = (decoder_dir / 'Audio.cpp').read_text(encoding='utf-8')
    header = (decoder_dir / 'Audio.h').read_text(encoding='utf-8')
    methods = ('read_WAV_Header', 'processWebFile', 'processWebStream',
               'webPeerClosed', 'readWebWavBody', 'processWebWav', 'readMetadata',
               'playAudioData', 'sendBytes', 'playChunk', 'getAudioFileDuration')

    with tempfile.TemporaryDirectory() as temp:
        directory = Path(temp)
        buffer_class = header.index('class AudioBuffer {')
        buffer_class_end = header.index('\n};', buffer_class) + len('\n};')
        buffer_methods = decoder.index('AudioBuffer::AudioBuffer(')
        buffer_methods_end = decoder.index('Audio::Audio(', buffer_methods)
        (directory / 'audio_buffer.inc').write_text(
            header[buffer_class:buffer_class_end] + '\n\n' + decoder[buffer_methods:buffer_methods_end],
            encoding='utf-8',
        )
        bodies = []
        for method in methods:
            signature = re.search(rf'^\w+ Audio::{method}\(', decoder, re.MULTILINE)
            if signature is None:
                raise ValueError(f'Cannot find Audio::{method}')
            end = decoder.index('\n//----', signature.end())
            bodies.append(decoder[signature.start():end])
        (directory / 'wav_methods.inc').write_text('\n\n'.join(bodies), encoding='utf-8')
        fixture = test_dir / 'wav_http_fixture.cpp'
        executable = directory / 'wav_http_fixture.exe' if os.name == 'nt' else directory / 'wav_http_fixture'
        if Path(compiler).stem.lower() in {'cl', 'clang-cl'}:
            command = [compiler, '/nologo', '/std:c++17', '/EHsc', '/utf-8',
                       f'/I{directory}', f'/I{decoder_dir}', str(fixture), f'/Fe:{executable}']
        else:
            command = [compiler, '-std=c++17', f'-I{directory}', f'-I{decoder_dir}',
                       str(fixture), '-o', str(executable)]
        subprocess.run(command, cwd=directory, check=True)
        return subprocess.check_output([str(executable), *arguments], cwd=directory, text=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compiler', default='cl' if os.name == 'nt' else 'c++')
    args = parser.parse_args()
    print(run_fixture(args.compiler, Path(__file__).resolve().parents[1]), end='')


if __name__ == '__main__':
    main()
