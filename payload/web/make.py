# Regenerates ../webpage.h from page.html. Run it after editing the page.
import pathlib
here = pathlib.Path(__file__).parent
lines = (here / 'page.html').read_text(encoding='utf-8').split('\n')
esc = lambda l: l.replace('\\', '\\\\').replace('"', '\\"').replace('??', '?\\?')
(here.parent / 'webpage.h').write_text(
    'static const char g_webui_html[] =\n' + ''.join('"%s\\n"\n' % esc(l) for l in lines if l) + ';\n',
    encoding='utf-8')
