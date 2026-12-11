import {createRoot, hydrateRoot} from 'react-dom/client';
import {Root} from './Root';
import {matchRoute} from './routes';

const container = document.getElementById('root')!;
const route = matchRoute(window.location.pathname);

if (route) {
  void route.load().then(({Component, meta}) => {
    // The built site ships each page already rendered; the dev server does not.
    if (container.childElementCount > 0) {
      hydrateRoot(container, <Root Page={Component} />);
    } else {
      document.title = meta.title;
      createRoot(container).render(<Root Page={Component} />);
    }
  });
}
