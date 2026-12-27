import './core.js';
import './error-handler.js';

Script.load = (name, source) => {
  return new Promise((resolve, reject) => {
    Script._load(name, source, async (evalResult, namespace) => {
      try {
        await evalResult;
        resolve(namespace);
      } catch (e) {
        reject(e);
      }
    });
  });
};
