import './core.js';
import './error-handler.js';

Script.load = (name, source) => {
  return new Promise((resolve, reject) => {
    Script._load(name, source, async evalResult => {
      try {
        await evalResult;
        const namespace = await import(name);
        resolve(namespace);
      } catch (e) {
        reject(e);
      }
    });
  });
};
