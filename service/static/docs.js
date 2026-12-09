// Renders the repository's docs/*.md, which the service serves under /docs/.
const DOCS_BASE = '/docs/';
const MARKED_URL = 'https://cdn.jsdelivr.net/npm/marked@17.0.1/lib/marked.esm.js';
const REPO_URL = 'https://github.com/QumirLabs/qumirdb/blob/master/';
// Plain relative .md paths only: ?doc= must not reach other URLs of the site.
const DOC_PATH = /^(?:[\w-]+\/)*[\w-][\w.-]*\.md$/;

const content = document.getElementById('docs-content');

function sectionOf(doc) {
  const slash = doc.lastIndexOf('/');
  return slash < 0 ? doc : doc.slice(0, slash + 1);
}

// GitHub-style heading anchors, which the docs link to.
function addHeadingIds() {
  const used = new Map();
  for (const heading of content.querySelectorAll('h1, h2, h3, h4, h5, h6')) {
    const slug = heading.textContent.trim().toLowerCase()
      .replace(/[^\p{L}\p{N}\s_-]/gu, '')
      .replace(/\s/g, '-');
    const count = used.get(slug) || 0;
    used.set(slug, count + 1);
    heading.id = count ? `${slug}-${count}` : slug;
  }
}

// Links to other docs stay in the viewer; links to other repository files go to GitHub.
function rewriteLinks(doc) {
  const base = new URL(DOCS_BASE + doc, location.origin);
  for (const link of content.querySelectorAll('a[href]')) {
    const href = link.getAttribute('href');
    if (href.startsWith('#') || /^[a-z][a-z0-9+.-]*:/i.test(href)) {
      continue;
    }
    const target = new URL(href, base);
    const path = target.pathname;
    if (path.startsWith(DOCS_BASE) && DOC_PATH.test(path.slice(DOCS_BASE.length))) {
      link.href = `?doc=${path.slice(DOCS_BASE.length)}${target.hash}`;
    } else {
      link.href = REPO_URL + path.slice(1) + target.hash;
    }
  }
}

async function render() {
  const doc = new URLSearchParams(location.search).get('doc') || 'index.md';
  for (const link of document.querySelectorAll('#docs-nav a')) {
    link.classList.toggle('active', sectionOf(link.dataset.doc) === sectionOf(doc));
  }
  try {
    if (!DOC_PATH.test(doc)) {
      throw new Error('not a docs page');
    }
    const [{ marked }, response] = await Promise.all([import(MARKED_URL), fetch(DOCS_BASE + doc)]);
    if (!response.ok) {
      throw new Error(`HTTP ${response.status}`);
    }
    content.innerHTML = marked.parse(await response.text());
    content.classList.toggle('docs-index', doc === 'index.md');
  } catch (error) {
    content.textContent = `Cannot load ${doc}: ${error.message}`;
    return;
  }
  addHeadingIds();
  rewriteLinks(doc);
  document.title = `${content.querySelector('h1')?.textContent || doc} - QumirDB Docs`;
  if (location.hash) {
    document.getElementById(decodeURIComponent(location.hash.slice(1)))?.scrollIntoView();
  }
}

render();
