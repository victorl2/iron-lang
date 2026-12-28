import {useRef, useState} from 'react';
import {Tab, TabList} from '@astryxdesign/core/TabList';
import {useClipboard} from '@astryxdesign/core/hooks';
import {GITHUB_REPO, SITE_URL} from '../site';
import {UNIX_COMMAND, WINDOWS_COMMAND, useDetectedPlatform, type Platform} from '../install';
import {Forge} from './Forge';
import {MagneticField} from './MagneticField';
import {Icon} from './Icon';

const prompt = `Install Iron from ${SITE_URL}/install/ and run Hello World.`;
const platforms = [
  {name: 'macOS / Linux', id: 'unix', text: UNIX_COMMAND},
  {name: 'Windows PowerShell', id: 'windows', text: WINDOWS_COMMAND},
] as const;

function Command({text}: {text: string}) {
  const {copy, isCopied} = useClipboard({announce: 'Copied'});
  const code = useRef<HTMLElement>(null);
  const [manual, setManual] = useState(false);
  async function copyText() {
    const ok = await copy(text);
    if (!ok && code.current) window.getSelection()?.selectAllChildren(code.current);
    setManual(!ok);
  }
  return (
    <>
      <Icon name="prompt" />
      <code ref={code}>
        {text.split(/(https:\/\/\S+)/).map((piece, i) => (i % 2 ? <span key={i}>{piece}</span> : piece))}
      </code>
      <button className="copy" onClick={copyText} aria-label={isCopied ? 'Copied' : 'Copy to clipboard'}>
        <Icon name={isCopied ? 'check' : 'copy'} />
        {isCopied ? 'Copied' : 'Copy'}
      </button>
      {manual && <small role="status">Text selected. Copy it with your device’s copy command.</small>}
    </>
  );
}

function Installer() {
  const detected = useDetectedPlatform();
  const [method, setMethod] = useState('agent');
  const [platform, setPlatform] = useState<Platform>();
  const terminal = platform ?? detected?.platform ?? 'unix';
  const active = method === 'agent' ? 'agent' : terminal;
  return (
    <section id="install" aria-label="Install Iron">
      <div className="install-head">
        <div className="install-title">
          <h2>Install Iron</h2>
          <a href={GITHUB_REPO + '/releases'}>
            {__IRON_VERSION__} <Icon name="external" />
          </a>
        </div>
        <div className="methods">
          <TabList role="tablist" aria-label="Install Iron" value={method} onChange={setMethod}>
            <Tab panelId="setup-agent" value="agent" label="Agent" />
            <Tab panelId="setup-terminal" value="terminal" label="Terminal" />
          </TabList>
          {method === 'terminal' && (
            <select
              aria-label="Terminal platform"
              value={terminal}
              onChange={(e) => setPlatform(e.target.value as Platform)}>
              {platforms.map(({id, name}) => (
                <option key={id} value={id}>
                  {name}
                </option>
              ))}
            </select>
          )}
        </div>
      </div>
      <div role="tabpanel" id="setup-agent" aria-label="Agent" hidden={method !== 'agent'}>
        <div className="command">
          <noscript>Agent</noscript>
          <Command key={active} text={prompt} />
        </div>
      </div>
      <div role="tabpanel" id="setup-terminal" aria-label="Terminal" hidden={method !== 'terminal'}>
        {platforms.map(({id, text, name}) => (
          <div key={id} className="command" hidden={id !== active}>
            <noscript>{name}</noscript>
            <Command key={active} text={text} />
          </div>
        ))}
      </div>
    </section>
  );
}

function Navigation() {
  return (
    <nav className="resources" aria-label="Main navigation">
      <a href="/docs/">
        Docs <Icon name="external" />
      </a>
      <a href="/lsp/">
        Editors <Icon name="external" />
      </a>
      <a className="github" href={GITHUB_REPO}>
        <svg viewBox="0 0 32 32" width="28" height="28" aria-hidden="true">
          <path fill="currentColor" d="m16 1 4.45 9.5L31 12l-7.6 7.55L25.3 30 16 25l-9.3 5 1.9-10.45L1 12l10.55-1.5Z" />
          <path fill="#ffc079" d="m16 1-4.45 9.5L1 12l15 5Z" />
          <path fill="#ff8a35" d="m16 1 4.45 9.5L16 17Z M31 12 16 17l7.4 2.55Z M6.7 30 16 25v-8Z" />
          <path fill="#cb3a0a" d="M16 17v8l9.3 5Z M1 12l7.6 7.55L16 17Z" />
        </svg>
        GitHub
      </a>
    </nav>
  );
}

export function LandingHero() {
  return (
    <header className="vista wrap" id="top">
      <a className="skip" href="#examples">
        Skip to examples
      </a>
      <div className="mast">
        <Forge />
        <Navigation />
      </div>
      <div className="lead">
        <MagneticField />
        <h1>
          A language for humans <br />
          and machines alike<span>.</span>
        </h1>
        <p className="pitch">
          Iron compiles to <a href="#compiler">native code</a> with <a href="#memory">explicit memory</a> control <br />
          and <a href="#concurrency">parallel loops</a>. No garbage collector.
        </p>
      </div>
      <Installer />
      <nav className="links" aria-label="Explore Iron">
        <a href="#benchmarks">
          Benchmarks <Icon name="down" />
        </a>
        <a href="#examples">
          Examples <Icon name="down" />
        </a>
        <a href="/install/">
          Install guide <Icon name="external" />
        </a>
      </nav>
    </header>
  );
}
